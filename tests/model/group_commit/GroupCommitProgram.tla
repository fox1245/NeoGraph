------------------------------ MODULE GroupCommitProgram ------------------------------
(***************************************************************************************)
(* Program store publication batch and commit queue, checked against an explicit       *)
(* single-publication reference model.                                                 *)
(*                                                                                     *)
(* Covered family: two parents pa, pb; children c1..c3 of pa and c4 of pb; publications *)
(* of kinds spawn (a child's first publication with its relation insert), end (a       *)
(* child's terminal publication with its relation update) and plain increment (a run's *)
(* own journal, here pa's, with the epoch guard of its own relation head). One store   *)
(* process holds the queue and the drain; one batch in flight; crash, failed COMMIT    *)
(* and parent takeover each at most Max* times. Constant Active picks the scenario.    *)
(*                                                                                     *)
(* State: `dur` is the durable copy, `vol` the copy inside the open transaction, `sp`   *)
(* the savepoint of the member being applied, `bPre` the state at BEGIN. A crash keeps *)
(* only `dur`. `serState`/`serVerdict` are the serial shadow: SerialPublish applied in  *)
(* batch order at each COMMIT, never computed from the batch's own steps.              *)
(*                                                                                     *)
(* Code facts modelled: writer fence below stored -> Stale                             *)
(* (memory_v3_reads.cpp:705, sqlite_transition_store.cpp:4710); head fence differs ->   *)
(* Conflict, exact retry at the head -> AlreadyPresent, journal head mismatch ->         *)
(* Conflict (transition_validator.h:1687-1738); epoch guard, spawn insert (parent fence *)
(* equality, budget aggregate, epoch+1, count, open+1) and end update (no parent read,  *)
(* epoch+1, open-1; a completion that is not admitted is skipped and the publication    *)
(* still commits) (transition_validator.h:870-1024, 1621-1661); the stage order         *)
(* segments, index rows, run ref CAS, relation ref CAS, read-set check, each refusal     *)
(* after the member's first writes (sqlite_v3_writer.cpp:598-984).                       *)
(*                                                                                     *)
(* Abstractions: the stage's refusal after first writes is made reachable by giving    *)
(* e1 and ia the same effect key "k" (a unique index row); `wrote` stands for the       *)
(* segment rows; the validator's predicates are written twice (SerialPublish and        *)
(* StageValidate), so P1 checks savepoints, plan base, CAS, recheck and delivery, not    *)
(* the predicates themselves. Left out: leases, close of a head, Publishing rows,       *)
(* parent-not-Running, context/hook/synthesis histories, child takeovers, a second      *)
(* store process, threads and executors.                                               *)
(*                                                                                     *)
(* Contract properties modelled: serial equivalence for a batch whose COMMIT           *)
(* succeeds; a COMMIT error is "outcome unknown", the log has the whole batch or       *)
(* none of it, every member gets the error, an exact retry finds AlreadyPresent or       *)
(* publishes; a zero-row CAS is member-scoped and re-evaluated in the batch              *)
(* transaction, and a batch-scoped error after released members undoes them all.         *)
(*                                                                                     *)
(* NAMED ASSUMPTIONS (threads, locks, executors are outside the model):                  *)
(*  A1 one drain per store; the queue lock makes Enqueue's append-and-lead and the       *)
(*     drain's empty-check-and-clear atomic (ClearOutsideLock is the mutant of A1);      *)
(*  A2 the drain holds no store mutex while it posts completions, never runs a caller's *)
(*     continuation and never waits for a caller: a Deliver is one post;                *)
(*  A3 a takeover and every reader take the store mutex, so none acts inside a batch;    *)
(*  A4 a caller's continuation runs only after its completion is posted (no member's    *)
(*     result is observable before Deliver); weak fairness of the drain's actions.      *)
(***************************************************************************************)
EXTENDS Naturals, Sequences, FiniteSets, TLC

CONSTANTS Active, MaxCrash, MaxFail, MaxBatchError, MaxTakeover, MaxBatch, Mutant

Mutants == {"none", "DeliverAtRelease", "PlanFromPreBatch", "AbortWholeBatch",
            "DeliverRefusalsAfterFailedCommit", "RetryCommitReportPublished",
            "NoRollbackTo", "DrainWaitsForSecond", "BlindPreBatch",
            "BudgetFromPreBatch", "FenceAtEnqueue", "DurableAtRelease",
            "NonPrefixBatch", "ClearOutsideLock", "BatchErrorKeepsReleased",
            "BatchErrorAsMemberScoped"}
ASSUME Mutant \in Mutants

Parents  == {"pa", "pb"}
Children == {"c1", "c2", "c3", "c4"}
Runs     == Parents \cup Children
Grant    == ("c1" :> 1) @@ ("c2" :> 2) @@ ("c3" :> 1) @@ ("c4" :> 1)
Alloc    == ("pa" :> 2) @@ ("pb" :> 1)
TakeoverTargets == {"pa"}

PubRow(kind, run, par, expSeq, expFence, pfence, eff, guard) ==
  [kind |-> kind, run |-> run, par |-> par, expSeq |-> expSeq, expFence |-> expFence,
   pfence |-> pfence, eff |-> eff, guard |-> guard]
Table ==
     ("s1" :> PubRow("spawn", "c1", "pa", 0, 1, 1, "none", FALSE))
  @@ ("s2" :> PubRow("spawn", "c2", "pa", 0, 1, 1, "none", FALSE))
  @@ ("s3" :> PubRow("spawn", "c3", "pa", 0, 1, 1, "none", FALSE))
  @@ ("s4" :> PubRow("spawn", "c4", "pb", 0, 1, 1, "none", FALSE))
  @@ ("e1" :> PubRow("end",   "c1", "pa", 1, 1, 0, "k",    FALSE))
  @@ ("ia" :> PubRow("inc",   "pa", "-",  1, 1, 0, "k",    TRUE))
AllPubs == DOMAIN Table
ASSUME Active \subseteq AllPubs
D(m) == Table[m]
Effs(m) == IF D(m).eff = "none" THEN {} ELSE {D(m).eff}
RelStream(m) == IF D(m).kind \in {"spawn", "end"} THEN D(m).par ELSE "-"
SameStream(m1, m2) == D(m1).run = D(m2).run \/ (RelStream(m1) # "-" /\ RelStream(m1) = RelStream(m2))

Normal   == {"Published", "AlreadyPresent", "Conflict", "Stale", "StageRefused"}
Refusals == {"AlreadyPresent", "Conflict", "Stale", "StageRefused"}
Errors   == {"CommitFailed", "BatchError"}   \* exceptions: the caller may re-issue the same bytes

S0 == [ref   |-> [r \in Runs |-> IF r \in Parents THEN [seq |-> 1, fence |-> 1, last |-> "init"]
                                                  ELSE [seq |-> 0, fence |-> 0, last |-> "none"]],
       head  |-> [p \in Parents |-> [epoch |-> 0, open |-> 0, budget |-> 0]],
       row   |-> [c \in Children |-> "none"],
       log   |-> [p \in Parents |-> <<>>],
       eff   |-> {},
       wrote |-> {}]
NoState == S0   \* placeholder for vol/sp/bPre/bPost while no batch is in flight

(*********************************** the serial spec **********************************)
Write(s, m) ==
  LET d == D(m)  cur == s.ref[d.run] IN
  CASE d.kind = "spawn" ->
         LET h == s.head[d.par] IN
         [s EXCEPT !.ref[d.run]  = [seq |-> 1, fence |-> d.expFence, last |-> m],
                   !.row[d.run]  = "open",
                   !.head[d.par] = [epoch |-> h.epoch + 1, open |-> h.open + 1,
                                    budget |-> h.budget + Grant[d.run]],
                   !.log[d.par]  = Append(@, [e |-> h.epoch + 1, by |-> m]),
                   !.eff = @ \cup Effs(m), !.wrote = @ \cup {m}]
    [] d.kind = "end" /\ s.row[d.run] = "open" ->
         LET h == s.head[d.par] IN
         [s EXCEPT !.ref[d.run]  = [cur EXCEPT !.seq = @ + 1, !.last = m],
                   !.row[d.run]  = "ended",
                   !.head[d.par] = [h EXCEPT !.epoch = @ + 1, !.open = @ - 1],
                   !.log[d.par]  = Append(@, [e |-> h.epoch + 1, by |-> m]),
                   !.eff = @ \cup Effs(m), !.wrote = @ \cup {m}]
    [] OTHER ->   \* a plain increment, or an end whose relation part is skipped
         [s EXCEPT !.ref[d.run] = [cur EXCEPT !.seq = @ + 1, !.last = m],
                   !.eff = @ \cup Effs(m), !.wrote = @ \cup {m}]

(* One publication alone in its own transaction: the specification of "serial". *)
SerialPublish(s, m, ee) ==
  LET d == D(m)  cur == s.ref[d.run]  here == cur.seq > 0 IN
  IF      here /\ d.expFence < cur.fence  THEN [st |-> s, v |-> "Stale"]
  ELSE IF here /\ d.expFence # cur.fence  THEN [st |-> s, v |-> "Conflict"]
  ELSE IF here /\ cur.last = m            THEN [st |-> s, v |-> "AlreadyPresent"]
  ELSE IF cur.seq # d.expSeq              THEN [st |-> s, v |-> "Conflict"]
  ELSE IF d.guard /\ s.head[d.run].epoch # ee THEN [st |-> s, v |-> "Conflict"]
  ELSE IF d.kind = "spawn" /\ s.ref[d.par].fence # d.pfence THEN [st |-> s, v |-> "Conflict"]
  ELSE IF d.kind = "spawn" /\ s.head[d.par].budget + Grant[d.run] > Alloc[d.par]
                                          THEN [st |-> s, v |-> "Conflict"]
  ELSE IF Effs(m) \cap s.eff # {}         THEN [st |-> s, v |-> "StageRefused"]
  ELSE [st |-> Write(s, m), v |-> "Published"]

TakeoverOf(s, p) == [s EXCEPT !.ref[p] = [seq |-> @.seq + 1, fence |-> @.fence + 1, last |-> "takeover"]]

VARIABLES dur, vol, sp, bPre, bPost, queue, bMem, bI, stageOut, bRes, bOut, bKind, bD, bPhase,
          inFlight, drainPc, status, delivered, committed, expEpoch, enqFenceOK,
          serState, serVerdict, badFence, fifoBroken, crashes, fails, batchErrs, takeovers,
          wCrashAfterCommit, wCrashBeforeCommit, wFail, wTOQueued, wTOBetween, wEndAfterTO

vars == <<dur, vol, sp, bPre, bPost, queue, bMem, bI, stageOut, bRes, bOut, bKind, bD, bPhase,
          inFlight, drainPc, status, delivered, committed, expEpoch, enqFenceOK,
          serState, serVerdict, badFence, fifoBroken, crashes, fails, batchErrs, takeovers,
          wCrashAfterCommit, wCrashBeforeCommit, wFail, wTOQueued, wTOBetween, wEndAfterTO>>

RECURSIVE FoldPub(_, _)
FoldPub(s, ms) ==
  IF ms = <<>> THEN [st |-> s, vs |-> <<>>]
  ELSE LET r == SerialPublish(s, Head(ms), expEpoch[Head(ms)])
           rest == FoldPub(r.st, Tail(ms))
       IN [st |-> rest.st, vs |-> <<r.v>> \o rest.vs]

Members == {bMem[i] : i \in 1..Len(bMem)}
SerialVerdicts(F) == [x \in AllPubs |-> IF \E i \in 1..Len(bMem) : bMem[i] = x
                                        THEN F.vs[CHOOSE i \in 1..Len(bMem) : bMem[i] = x]
                                        ELSE serVerdict[x]]

RECURSIVE Pick(_, _, _)
Pick(q, I, i) == IF i > Len(q) THEN <<>> ELSE (IF i \in I THEN <<q[i]>> ELSE <<>>) \o Pick(q, I, i + 1)

DistinctRuns(q, I) == \A i, j \in I : i # j => D(q[i]).run # D(q[j]).run
Min(a, b) == IF a < b THEN a ELSE b
TakeLen == LET n == Min(Len(queue), MaxBatch) IN
           CHOOSE k \in 1..n : DistinctRuns(queue, 1..k) /\ (k = n \/ ~DistinctRuns(queue, 1..(k + 1)))
Choices == IF Mutant = "NonPrefixBatch"
           THEN {I \in SUBSET (1..Len(queue)) : I # {} /\ Cardinality(I) <= MaxBatch /\ DistinctRuns(queue, I)}
           ELSE {1..TakeLen}

Pre(m) == IF m = "e1" THEN delivered["s1"] \in {"Published", "AlreadyPresent"} ELSE TRUE

Init ==
  /\ dur = S0 /\ vol = NoState /\ sp = NoState /\ bPre = NoState /\ bPost = NoState
  /\ queue = <<>> /\ bMem = <<>> /\ bI = 0 /\ stageOut = "-"
  /\ bRes = [x \in AllPubs |-> "-"] /\ bOut = [x \in AllPubs |-> "-"] /\ bKind = "none" /\ bD = 0
  /\ bPhase = "idle" /\ inFlight = FALSE /\ drainPc = "run"
  /\ status = [x \in AllPubs |-> "new"] /\ delivered = [x \in AllPubs |-> "-"]
  /\ committed = {} /\ expEpoch = [x \in AllPubs |-> 0] /\ enqFenceOK = [x \in AllPubs |-> FALSE]
  /\ serState = S0 /\ serVerdict = [x \in AllPubs |-> "-"]
  /\ badFence = FALSE /\ fifoBroken = FALSE /\ crashes = 0 /\ fails = 0 /\ batchErrs = 0 /\ takeovers = 0
  /\ wCrashAfterCommit = FALSE /\ wCrashBeforeCommit = FALSE /\ wTOQueued = {} /\ wFail = [reached |-> {}, lost |-> {}]
  /\ wTOBetween = FALSE /\ wEndAfterTO = FALSE

IdleBatch ==
  /\ vol' = NoState /\ sp' = NoState /\ bPre' = NoState /\ bPost' = NoState
  /\ bMem' = <<>> /\ bI' = 0 /\ stageOut' = "-" /\ bRes' = [x \in AllPubs |-> "-"]
  /\ bOut' = [x \in AllPubs |-> "-"] /\ bKind' = "none" /\ bD' = 0 /\ bPhase' = "idle"

(* A caller issues (or, after a crash or an exception, re-issues the same bytes of) m. *)
Enqueue(m) ==
  /\ m \in Active /\ status[m] \in {"new", "lost", "failed"} /\ Pre(m)
  /\ queue' = Append(queue, m)
  /\ status' = [status EXCEPT ![m] = "queued"]
  /\ inFlight' = TRUE              \* under the queue lock: append, then lead if nothing is in flight
  /\ committed' = committed \ {m}
  /\ expEpoch' = IF D(m).guard /\ status[m] = "new"
                 THEN [expEpoch EXCEPT ![m] = dur.head[D(m).run].epoch] ELSE expEpoch
  /\ enqFenceOK' = IF Mutant = "FenceAtEnqueue" /\ D(m).kind = "spawn"
                   THEN [enqFenceOK EXCEPT ![m] = dur.ref[D(m).par].fence = D(m).pfence] ELSE enqFenceOK
  /\ UNCHANGED <<dur, vol, sp, bPre, bPost, bMem, bI, stageOut, bRes, bOut, bKind, bD, bPhase, drainPc,
                 delivered, serState, serVerdict, badFence, fifoBroken, crashes, fails, batchErrs, takeovers,
                 wCrashAfterCommit, wCrashBeforeCommit, wFail, wTOQueued, wTOBetween, wEndAfterTO>>

(* The drain takes whatever queued: the longest prefix with distinct runs, up to the cap. *)
StartBatch ==
  /\ inFlight /\ bPhase = "idle" /\ drainPc = "run" /\ queue # <<>>
  /\ Mutant = "DrainWaitsForSecond" => Len(queue) >= 2
  /\ \E I \in Choices :
       /\ bMem' = Pick(queue, I, 1)
       /\ queue' = Pick(queue, (1..Len(queue)) \ I, 1)
       /\ fifoBroken' = (fifoBroken \/ \E i \in I, j \in (1..Len(queue)) \ I :
                                         j < i /\ SameStream(queue[i], queue[j]))
       /\ status' = [x \in AllPubs |-> IF \E i \in I : queue[i] = x THEN "batch" ELSE status[x]]
  /\ bPhase' = "apply" /\ bI' = 1 /\ bPre' = dur /\ vol' = dur /\ sp' = dur /\ bPost' = NoState
  /\ UNCHANGED <<dur, stageOut, bRes, bOut, bKind, bD, inFlight, drainPc, delivered, committed,
                 expEpoch, enqFenceOK, serState, serVerdict, badFence, crashes, fails, batchErrs, takeovers,
                 wCrashAfterCommit, wCrashBeforeCommit, wFail, wTOQueued, wTOBetween, wEndAfterTO>>

(*************************************** members ***************************************)
Base == IF Mutant \in {"PlanFromPreBatch", "BlindPreBatch"} THEN bPre ELSE vol

(* The validator's reads (no writes): Stale, Conflict, AlreadyPresent or Proceed. *)
StageValidate(b, m) ==
  LET d == D(m)  cur == b.ref[d.run]  here == cur.seq > 0
      fenceOK == IF Mutant = "FenceAtEnqueue" THEN enqFenceOK[m] ELSE b.ref[d.par].fence = d.pfence
      budgetBase == IF Mutant = "BudgetFromPreBatch" THEN bPre ELSE b
  IN IF      here /\ d.expFence < cur.fence  THEN "Stale"
     ELSE IF here /\ d.expFence # cur.fence  THEN "Conflict"
     ELSE IF here /\ cur.last = m            THEN "AlreadyPresent"
     ELSE IF cur.seq # d.expSeq              THEN "Conflict"
     ELSE IF d.guard /\ b.head[d.run].epoch # expEpoch[m] THEN "Conflict"
     ELSE IF d.kind = "spawn" /\ ~fenceOK    THEN "Conflict"
     ELSE IF d.kind = "spawn" /\ budgetBase.head[d.par].budget + Grant[d.run] > Alloc[d.par]
                                             THEN "Conflict"
     ELSE "Proceed"

PlannedRef(b, m) == LET d == D(m) IN
  IF d.kind = "spawn" THEN [seq |-> 1, fence |-> d.expFence, last |-> m]
  ELSE [b.ref[d.run] EXCEPT !.seq = @ + 1, !.last = m]
MovesRelation(b, m) == D(m).kind = "spawn" \/ (D(m).kind = "end" /\ b.row[D(m).run] = "open")
PlannedHead(b, m) == LET d == D(m)  h == b.head[d.par] IN
  IF d.kind = "spawn" THEN [epoch |-> h.epoch + 1, open |-> h.open + 1, budget |-> h.budget + Grant[d.run]]
  ELSE [h EXCEPT !.epoch = @ + 1, !.open = @ - 1]

(* The stage's steps on the live transaction l, planned from b, in the writer's order. *)
StageWrite(b, l, m) ==
  LET d == D(m)
      blind == Mutant = "BlindPreBatch"
      rel == MovesRelation(b, m)
      w1 == [l EXCEPT !.wrote = @ \cup {m}]                    \* 2. segments
      w2 == [w1 EXCEPT !.eff = @ \cup Effs(m)]                  \* 3. index rows
      w3 == [w2 EXCEPT !.ref[d.run] = PlannedRef(b, m)]         \* 4. run ref CAS
      w4 == IF rel                                              \*    relation ref CAS
            THEN [w3 EXCEPT !.row[d.run] = IF d.kind = "spawn" THEN "open" ELSE "ended",
                            !.head[d.par] = PlannedHead(b, m),
                            !.log[d.par] = Append(@, [e |-> b.head[d.par].epoch + 1, by |-> m])]
            ELSE w3
  IN IF Effs(m) \cap l.eff # {}                                       THEN [st |-> w1, out |-> "StageRefused"]
     ELSE IF ~blind /\ b.ref[d.run] # l.ref[d.run]                    THEN [st |-> w2, out |-> "RefMismatch"]
     ELSE IF ~blind /\ rel /\ b.head[d.par] # l.head[d.par]           THEN [st |-> w3, out |-> "RefMismatch"]
     ELSE IF ~blind /\ d.kind = "spawn" /\ b.ref[d.par] # l.ref[d.par] THEN [st |-> w4, out |-> "RefMismatch"]
     ELSE [st |-> w4, out |-> "Published"]                            \* 5. read-set check passed

(* SAVEPOINT m_k, then the member-scoped body: validate, then the stage's writes. *)
MemberStart ==
  /\ bPhase = "apply" /\ bI <= Len(bMem) /\ stageOut = "-"
  /\ LET m == bMem[bI]
         v == StageValidate(Base, m)
         w == StageWrite(Base, vol, m)
     IN /\ sp' = vol
        /\ stageOut' = IF v # "Proceed" THEN v ELSE w.out
        /\ vol' = IF v # "Proceed" THEN vol ELSE w.st
  /\ UNCHANGED <<dur, bPre, bPost, queue, bMem, bI, bRes, bOut, bKind, bD, bPhase, inFlight, drainPc,
                 status, delivered, committed, expEpoch, enqFenceOK, serState, serVerdict, badFence,
                 fifoBroken, crashes, fails, batchErrs, takeovers, wCrashAfterCommit, wCrashBeforeCommit, wFail,
                 wTOQueued, wTOBetween, wEndAfterTO>>

(* RELEASE m_k, or ROLLBACK TO m_k; RELEASE m_k (a RefMismatch is re-checked in the batch tx). *)
MemberEnd ==
  /\ bPhase = "apply" /\ stageOut # "-"
  /\ LET m == bMem[bI]
         d == D(m)
         admitted == stageOut = "Published"
         back == IF admitted \/ Mutant = "NoRollbackTo" THEN vol ELSE sp
         res == IF stageOut = "RefMismatch"
                THEN (IF StageValidate(back, m) = "Proceed" THEN "StageRefused" ELSE StageValidate(back, m))
                ELSE stageOut
         abort == Mutant = "AbortWholeBatch" /\ ~admitted
         nv == IF abort THEN bPre ELSE back
         nres == IF abort THEN [x \in AllPubs |-> IF x \in Members THEN res ELSE "-"]
                 ELSE [bRes EXCEPT ![m] = res]
         early == Mutant = "DeliverAtRelease"
     IN /\ vol' = nv
        /\ bRes' = nres
        /\ bI' = IF abort THEN Len(bMem) + 1 ELSE bI + 1
        /\ badFence' = (badFence \/ (admitted /\ d.kind = "spawn" /\ d.pfence < vol.ref[d.par].fence))
        /\ wEndAfterTO' = (wEndAfterTO \/ (admitted /\ d.kind = "end" /\ vol.ref[d.par].fence > 1))
        /\ dur' = IF Mutant = "DurableAtRelease" THEN nv ELSE dur
        /\ delivered' = IF early THEN [delivered EXCEPT ![m] = res] ELSE delivered
        /\ status' = IF early THEN [status EXCEPT ![m] = "done"] ELSE status
  /\ stageOut' = "-"
  /\ UNCHANGED <<sp, bPre, bPost, queue, bMem, bOut, bKind, bD, bPhase, inFlight, drainPc, committed,
                 expEpoch, enqFenceOK, serState, serVerdict, fifoBroken, crashes, fails, batchErrs, takeovers,
                 wCrashAfterCommit, wCrashBeforeCommit, wFail, wTOQueued, wTOBetween>>

(*************************************** COMMIT ****************************************)
AllApplied == bPhase = "apply" /\ bI > Len(bMem) /\ stageOut = "-"

CommitOK ==
  /\ AllApplied
  /\ LET F == FoldPub(serState, bMem) IN
       /\ serState' = F.st
       /\ serVerdict' = SerialVerdicts(F)
  /\ dur' = vol /\ bPost' = vol /\ committed' = committed \cup Members
  /\ bOut' = bRes /\ bKind' = "ok" /\ bPhase' = "deliver" /\ bD' = 1
  /\ UNCHANGED <<vol, sp, bPre, queue, bMem, bI, stageOut, bRes, inFlight, drainPc, status, delivered,
                 expEpoch, enqFenceOK, badFence, fifoBroken, crashes, fails, batchErrs, takeovers,
                 wCrashAfterCommit, wCrashBeforeCommit, wFail, wTOQueued, wTOBetween, wEndAfterTO>>

(* A failed COMMIT: SQLite's error does not say whether the commit frame reached the disk. *)
CommitFail ==
  /\ AllApplied /\ fails < MaxFail
  /\ fails' = fails + 1
  /\ \E reached \in BOOLEAN :
       LET F == FoldPub(serState, bMem)
           liar == Mutant = "RetryCommitReportPublished" /\ ~reached
       IN /\ dur' = IF reached THEN vol ELSE dur
          /\ bPost' = IF reached THEN vol ELSE bPre
          /\ serState' = IF reached \/ liar THEN F.st ELSE serState
          /\ serVerdict' = IF liar THEN SerialVerdicts(F) ELSE serVerdict
          /\ committed' = IF liar THEN committed \cup Members ELSE committed
          /\ bOut' = IF liar THEN bRes
                     ELSE [x \in AllPubs |->
                             IF x \notin Members THEN "-"
                             ELSE IF Mutant = "DeliverRefusalsAfterFailedCommit" /\ bRes[x] \in Refusals
                                  THEN bRes[x] ELSE "CommitFailed"]
          /\ bKind' = IF liar THEN "ok" ELSE "commitfail"
          /\ wFail' = IF reached THEN [wFail EXCEPT !.reached = @ \cup Members]
                      ELSE [wFail EXCEPT !.lost = @ \cup Members]
  /\ bPhase' = "deliver" /\ bD' = 1
  /\ UNCHANGED <<vol, sp, bPre, queue, bMem, bI, stageOut, bRes, inFlight, drainPc, status, delivered,
                 expEpoch, enqFenceOK, badFence, fifoBroken, crashes, batchErrs, takeovers,
                 wCrashAfterCommit, wCrashBeforeCommit, wTOQueued, wTOBetween, wEndAfterTO>>

(* A batch-scoped error (a statement changing more than one row, an I/O error, a lost     *)
(* transaction, or a failed RELEASE / ROLLBACK TO) after an earlier member was           *)
(* released: ROLLBACK, the log has none of the batch, every member gets the error. The    *)
(* mutants keep the released members (KeepsReleased), or treat the error as the member's   *)
(* and go on although SQLite may already have rolled the whole transaction back.         *)
BatchError ==
  /\ bPhase = "apply" /\ bI > 1 /\ bI <= Len(bMem) /\ stageOut = "-" /\ batchErrs < MaxBatchError
  /\ batchErrs' = batchErrs + 1
  /\ IF Mutant = "BatchErrorAsMemberScoped"
     THEN \E autoRollback \in BOOLEAN :
            /\ vol' = IF autoRollback THEN bPre ELSE vol
            /\ bRes' = [bRes EXCEPT ![bMem[bI]] = "BatchError"]
            /\ bI' = bI + 1
            /\ UNCHANGED <<dur, bPost, bOut, bKind, bD, bPhase, committed>>
     ELSE IF Mutant = "BatchErrorKeepsReleased"
     THEN /\ dur' = vol /\ bPost' = vol /\ committed' = committed \cup {bMem[i] : i \in 1..(bI - 1)}
          /\ bOut' = [x \in AllPubs |-> IF x \notin Members THEN "-"
                                         ELSE IF \E i \in 1..(bI - 1) : bMem[i] = x THEN bRes[x] ELSE "BatchError"]
          /\ bKind' = "batcherror" /\ bPhase' = "deliver" /\ bD' = 1
          /\ UNCHANGED <<vol, bRes, bI>>
     ELSE /\ bOut' = [x \in AllPubs |-> IF x \in Members THEN "BatchError" ELSE "-"]
          /\ bPost' = bPre /\ bKind' = "batcherror" /\ bPhase' = "deliver" /\ bD' = 1
          /\ UNCHANGED <<dur, vol, bRes, bI, committed>>
  /\ UNCHANGED <<sp, bPre, queue, bMem, stageOut, inFlight, drainPc, status, delivered, expEpoch,
                 enqFenceOK, serState, serVerdict, badFence, fifoBroken, crashes, fails, takeovers,
                 wCrashAfterCommit, wCrashBeforeCommit, wFail, wTOQueued, wTOBetween, wEndAfterTO>>

(* Completions are posted in batch order, after the COMMIT returned. *)
Deliver ==
  /\ bPhase = "deliver" /\ bD <= Len(bMem)
  /\ LET m == bMem[bD] IN
       /\ delivered' = [delivered EXCEPT ![m] = bOut[m]]
       /\ status' = [status EXCEPT ![m] = IF bOut[m] \in Errors THEN "failed" ELSE "done"]
  /\ bD' = bD + 1
  /\ UNCHANGED <<dur, vol, sp, bPre, bPost, queue, bMem, bI, stageOut, bRes, bOut, bKind, bPhase,
                 inFlight, drainPc, committed, expEpoch, enqFenceOK, serState, serVerdict, badFence,
                 fifoBroken, crashes, fails, batchErrs, takeovers, wCrashAfterCommit, wCrashBeforeCommit, wFail,
                 wTOQueued, wTOBetween, wEndAfterTO>>

EndBatch ==
  /\ bPhase = "deliver" /\ bD > Len(bMem)
  /\ IdleBatch
  /\ UNCHANGED <<dur, queue, inFlight, drainPc, status, delivered, committed, expEpoch, enqFenceOK,
                 serState, serVerdict, badFence, fifoBroken, crashes, fails, batchErrs, takeovers,
                 wCrashAfterCommit, wCrashBeforeCommit, wFail, wTOQueued, wTOBetween, wEndAfterTO>>

(* The queue is empty: the drain clears in_flight under the queue lock (the mutant: in two steps). *)
DrainIdle ==
  /\ inFlight /\ bPhase = "idle" /\ drainPc = "run" /\ queue = <<>>
  /\ IF Mutant = "ClearOutsideLock" THEN drainPc' = "clearing" /\ inFlight' = inFlight
     ELSE inFlight' = FALSE /\ drainPc' = drainPc
  /\ UNCHANGED <<dur, vol, sp, bPre, bPost, queue, bMem, bI, stageOut, bRes, bOut, bKind, bD, bPhase,
                 status, delivered, committed, expEpoch, enqFenceOK, serState, serVerdict, badFence,
                 fifoBroken, crashes, fails, batchErrs, takeovers, wCrashAfterCommit, wCrashBeforeCommit, wFail,
                 wTOQueued, wTOBetween, wEndAfterTO>>
DrainClear ==
  /\ drainPc = "clearing"
  /\ inFlight' = FALSE /\ drainPc' = "run"
  /\ UNCHANGED <<dur, vol, sp, bPre, bPost, queue, bMem, bI, stageOut, bRes, bOut, bKind, bD, bPhase,
                 status, delivered, committed, expEpoch, enqFenceOK, serState, serVerdict, badFence,
                 fifoBroken, crashes, fails, batchErrs, takeovers, wCrashAfterCommit, wCrashBeforeCommit, wFail,
                 wTOQueued, wTOBetween, wEndAfterTO>>

(****************************** environment: crash, takeover ***************************)
(* The store process dies: only `dur` survives; queued and unanswered calls are lost and *)
(* their callers re-issue the same bytes after the restart (Enqueue from "lost").        *)
Crash ==
  /\ crashes < MaxCrash
  /\ crashes' = crashes + 1
  /\ queue' = <<>> /\ inFlight' = FALSE /\ drainPc' = "run"
  /\ status' = [x \in AllPubs |-> IF status[x] \in {"queued", "batch"} THEN "lost" ELSE status[x]]
  /\ wCrashAfterCommit' = (wCrashAfterCommit \/ (bPhase = "deliver" /\ bKind = "ok"))
  /\ wCrashBeforeCommit' = (wCrashBeforeCommit \/ (bPhase = "apply" /\ (bI > 1 \/ stageOut # "-")))
  /\ IdleBatch
  /\ UNCHANGED <<dur, delivered, committed, expEpoch, enqFenceOK, serState, serVerdict, badFence,
                 fifoBroken, fails, batchErrs, takeovers, wFail, wTOQueued, wTOBetween, wEndAfterTO>>

(* Another attempt takes the parent over outside a transaction: between batches, or       *)
(* between a batch's COMMIT and its posts (the drain holds no store mutex while it posts). *)
Takeover(p) ==
  /\ p \in TakeoverTargets /\ takeovers < MaxTakeover /\ bPhase \in {"idle", "deliver"}
  /\ takeovers' = takeovers + 1
  /\ dur' = TakeoverOf(dur, p) /\ serState' = TakeoverOf(serState, p)
  /\ bPre' = IF bPhase = "deliver" THEN TakeoverOf(bPre, p) ELSE bPre
  /\ bPost' = IF bPhase = "deliver" THEN TakeoverOf(bPost, p) ELSE bPost
  /\ wTOQueued' = wTOQueued \cup {x \in AllPubs : status[x] = "queued" /\ (D(x).run = p \/ RelStream(x) = p)}
  /\ wTOBetween' = (wTOBetween \/ inFlight)
  /\ UNCHANGED <<vol, sp, queue, bMem, bI, stageOut, bRes, bOut, bKind, bD, bPhase,
                 inFlight, drainPc, status, delivered, committed, expEpoch, enqFenceOK, serVerdict,
                 badFence, fifoBroken, crashes, fails, batchErrs, wCrashAfterCommit, wCrashBeforeCommit, wFail,
                 wEndAfterTO>>

Next ==
  \/ \E m \in AllPubs : Enqueue(m)
  \/ StartBatch \/ MemberStart \/ MemberEnd \/ CommitOK \/ CommitFail \/ BatchError \/ Deliver \/ EndBatch
  \/ DrainIdle \/ DrainClear \/ Crash \/ \E p \in Parents : Takeover(p)

Spec == Init /\ [][Next]_vars
        /\ WF_vars(StartBatch) /\ WF_vars(MemberStart) /\ WF_vars(MemberEnd) /\ WF_vars(CommitOK)
        /\ WF_vars(Deliver) /\ WF_vars(EndBatch) /\ WF_vars(DrainIdle) /\ WF_vars(DrainClear)

(************************************** properties *************************************)
RECURSIVE SumGrants(_, _)
SumGrants(s, cs) == IF cs = {} THEN 0
                    ELSE LET c == CHOOSE x \in cs : TRUE IN
                         (IF s.row[c] # "none" THEN Grant[c] ELSE 0) + SumGrants(s, cs \ {c})
ChildrenOf(p) == {c \in Children : \E m \in AllPubs : D(m).kind = "spawn" /\ D(m).run = c /\ D(m).par = p}

(* 1. For a batch whose COMMIT succeeded, the durable state and each verdict equal        *)
(* the serial spec's in batch order. The shadow also takes a batch whose failed COMMIT     *)
(* reached the log, so the durable state always equals it; typed verdicts come only       *)
(* from a successful COMMIT (P2a, P2c).                                                    *)
P1_SerialEquivalence ==
  /\ dur = serState
  /\ \A m \in AllPubs : delivered[m] \in Normal => delivered[m] = serVerdict[m]
(* 2a. No typed verdict before a durable COMMIT; a delivered Published stays durable. *)
P2a_NoVerdictBeforeDurableCommit ==
  \A m \in AllPubs : delivered[m] \in Normal =>
      /\ m \in committed
      /\ delivered[m] \in {"Published", "AlreadyPresent"} => m \in dur.wrote
(* 2b. At the answer, Published iff this application's rows are durable. *)
P2b_PublishedIffDurableAtAnswer ==
  bPhase = "deliver" =>
    \A i \in 1..Len(bMem) : bOut[bMem[i]] \in Normal =>
        (bOut[bMem[i]] = "Published" <=> bMem[i] \in dur.wrote \ bPre.wrote)
(* 2c. After a failed COMMIT or a batch-scoped error no member has a typed verdict. *)
P2c_FailedBatchNoTypedVerdict ==
  (bPhase = "deliver" /\ bKind \in {"commitfail", "batcherror"}) =>
    \A m \in Members : bOut[m] \in Errors
(* 3. A refused member writes nothing (its segment rows are gone at its RELEASE). *)
P3_RefusedWritesNothing ==
  bPhase \in {"apply", "deliver"} =>
    \A m \in ((IF bPhase = "apply" THEN vol.wrote ELSE dur.wrote) \ bPre.wrote) :
        bRes[m] = "Published" \/ (stageOut # "-" /\ m = bMem[bI])
(* 4. committed_budget <= the allocation in every durable state.                      *)
P4_BudgetWithinAllocation == \A p \in Parents : dur.head[p].budget <= Alloc[p]
(* 4x (added). The stored aggregate is the sum of the admitted children's grants. *)
P4x_BudgetIsSumOfGrants == \A p \in Parents : dur.head[p].budget = SumGrants(dur, ChildrenOf(p))
(* 5. The epoch chain has no gaps: relation segment i carries epoch i, the head the last. *)
(*    That its members are the admission order with refusals removed is P1:               *)
(*    each segment names its member and the shadow's log is built in batch order.        *)
P5_EpochChainGapless ==
  \A p \in Parents : /\ Len(dur.log[p]) = dur.head[p].epoch
                     /\ \A i \in 1..Len(dur.log[p]) : dur.log[p][i].e = i
(* 5x. The open count equals the open child rows. *)
P5x_OpenCountIsOpenRows ==
  \A p \in Parents : dur.head[p].open = Cardinality({c \in ChildrenOf(p) : dur.row[c] = "open"})
(* 6. No spawn is admitted under a fence lower than the stored one at its turn. *)
P6_NoSpawnUnderLowerFence == ~badFence
(* 7. A crash at any point leaves the durable state pre-batch or post-batch. *)
P7_CrashLeavesPreOrPost ==
  /\ bPhase = "apply" => dur = bPre
  /\ bPhase = "deliver" => dur \in {bPre, bPost}
(* 10. A batch-scoped error after released members undoes them all. *)
P10_BatchErrorUndoesAll ==
  (bPhase = "deliver" /\ bKind = "batcherror") =>
    (dur = bPre /\ \A m \in Members : bOut[m] = "BatchError")
(* 8. FIFO per stream: no member goes ahead of an earlier queued member of a stream it writes. *)
P8_FifoPerStream == ~fifoBroken
(* 9, as obligations: a non-empty queue has a drain, and a drain between batches can start one. *)
P9a_DrainOwed == Len(queue) > 0 => inFlight
P9b_DrainEnabled == (inFlight /\ bPhase = "idle" /\ drainPc = "run" /\ Len(queue) > 0) => ENABLED StartBatch
(* 9, temporal: every call that is queued or in a batch is eventually answered or lost by a crash. *)
P9_DrainLiveness == \A m \in Active : (status[m] \in {"queued", "batch"}) ~> (status[m] \notin {"queued", "batch"})

(* Fact check, not a contract (it has no mutant): a spawn is never answered Stale; a spawn  *)
(* under a taken-over parent is a Conflict via relation insert FenceMismatch.              *)
N1_SpawnNeverStale == \A m \in AllPubs : D(m).kind = "spawn" => delivered[m] # "Stale"

(******************* witnesses: each must be VIOLATED (the interleaving is reachable) ***********)
W1_NoRefusalThenAdmitSameStream ==
  ~ \E i, j \in 1..Len(bMem) : i < j /\ bRes[bMem[i]] \in Refusals /\ bRes[bMem[j]] = "Published"
                               /\ RelStream(bMem[i]) # "-" /\ RelStream(bMem[i]) = RelStream(bMem[j])
W2_NoDependentRefusalThenFailedCommit ==
  ~ (bPhase = "deliver" /\ bKind = "commitfail" /\
     \E m \in Members : bRes[m] \in Refusals /\ SerialPublish(bPre, m, expEpoch[m]).v = "Published")
W3_NoAlreadyPresentAfterCrashAfterCommit ==
  ~ (wCrashAfterCommit /\ \E m \in AllPubs : delivered[m] = "AlreadyPresent")
W4_NoCrashBeforeCommit == ~wCrashBeforeCommit
W5a_NoTakeoverBetweenBatches == ~wTOBetween
W5b_NoTakeoverBetweenEnqueueAndApply == ~ \E m \in wTOQueued : delivered[m] \in {"Conflict", "Stale"}
W6_NoTwoParentsOneBatch ==
  ~ \E i, j \in 1..Len(bMem) : RelStream(bMem[i]) = "pa" /\ bRes[bMem[i]] \in Refusals
                               /\ RelStream(bMem[j]) = "pb" /\ bRes[bMem[j]] = "Published"
W7_NoEndPublishedAfterParentTakeover == ~wEndAfterTO
W8_NoStageRefusedMidBatch == ~ \E i \in 1..Len(bMem) : bRes[bMem[i]] = "StageRefused"
W9_NoBatchErrorOverTwoParents ==
  ~ (bKind = "batcherror" /\ \E i, j \in 1..Len(bMem) : RelStream(bMem[i]) = "pa" /\ RelStream(bMem[j]) = "pb")
W10_NoWaveSplitAroundTakeover ==
  ~ \E m1, m2 \in AllPubs : /\ D(m1).kind = "spawn" /\ D(m2).kind = "spawn" /\ D(m1).par = D(m2).par
                            /\ delivered[m1] = "Published" /\ m2 \in wTOQueued /\ delivered[m2] \in Refusals
W11_NoRetryAlreadyPresentAfterFailedCommit ==
  ~ \E m \in AllPubs : delivered[m] = "AlreadyPresent" /\ m \in wFail.reached
W12_NoRetryPublishedAfterFailedCommit ==
  ~ \E m \in AllPubs : delivered[m] = "Published" /\ m \in wFail.lost
=======================================================================================
