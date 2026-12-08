---------------------------- MODULE ParentRel ----------------------------
(***************************************************************************)
(* Record format v3: a parent run, its lineage, its relation stream and    *)
(* its children's run refs, in a store that locks rows (PostgreSQL after   *)
(* the owner-scope lock is removed).                                       *)
(*                                                                         *)
(* Durable: the parent's run refs (one per generation: state, fence,       *)
(* remaining budget), the lineage's active run, the relation ref (epoch,   *)
(* count, open count, committed budget, closed) with its rows, and each    *)
(* child's run ref. Process-local: the parent attempt a process holds      *)
(* (run, fence), the child attempts it holds (fence), and its transaction  *)
(* in flight. A crash erases one process's local state and aborts its      *)
(* transaction.                                                            *)
(*                                                                         *)
(* A transaction that writes the relation ref locks it at its read (FOR    *)
(* UPDATE, design 6.3 step 2) and writes it at its commit. A ref it only   *)
(* reads (the parent's run ref on a spawn, the child's run ref on a        *)
(* standalone end, the relation ref on a parent's spend) is protected by   *)
(* the guard of that writer:                                               *)
(*   "lock"      FOR SHARE from the read to the commit                     *)
(*   "predicate" not locked; the write's statement compares the current   *)
(*               value with the value read; the statement and COMMIT are   *)
(*               separate steps, as in READ COMMITTED                      *)
(*   "separate"  compared by the earlier read only, not in the write       *)
(*   "none"      not compared: the write's compare-and-swap is on the      *)
(*               relation epoch only                                       *)
(* Lock order and deadlock are LockStore.tla's; here a transaction takes   *)
(* the locks of its read in one step.                                      *)
(*                                                                         *)
(* Other switches:                                                         *)
(*  RelationKey "logical"/"physical"  the relation stream's key            *)
(*  SpawnAdmission        what refuses an insert or advance: "both" the    *)
(*                        closed relation (:873, :885) and a parent that   *)
(*                        is not Running (:874, :886); "closed"; "state";  *)
(*                        "none"                                           *)
(*  ParentComparesRun     a parent-fenced relation write also compares the *)
(*                        writer's run id with the active generation's;    *)
(*                        the code compares the fence only (:862, :975)    *)
(*  SpawnRefusesEndedRow  a spawn that finds its row ended is refused; the *)
(*                        code answers relation_present (:866-872)         *)
(*  RowOpenCheck          an end is refused on a row that is not open      *)
(*                        (:960)                                           *)
(*  ReplaceKeepsBudget    a replacement carries the source's remaining     *)
(*                        budget (replacement.cpp:337-344)                 *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS Procs, Children, FirstRun, ReplacementRun, LogicalKey,
          MaxEpoch, MaxFence, BudgetInit, Actors,
          RelationKey, SpawnGuard, EndGuard, ParentReadGuard,
          SpawnAdmission, ParentComparesRun, SpawnRefusesEndedRow,
          RowOpenCheck, ReplaceKeepsBudget

Guards == {"lock", "predicate", "separate", "none"}
ASSUME RelationKey \in {"logical", "physical"}
ASSUME SpawnGuard \in Guards /\ EndGuard \in Guards
ASSUME ParentReadGuard \in {"lock", "predicate", "none"}
ASSUME SpawnAdmission \in {"both", "closed", "state", "none"}
ASSUME MaxEpoch \in 1..8 /\ MaxFence \in 1..4 /\ BudgetInit \in 1..3
ASSUME Actors \subseteq {"spawn", "insert", "endUnstarted", "childEnd", "standaloneEnd",
                         "childTakeover", "parentTakeover", "replace", "spend", "wait",
                         "finish", "crash", "share"}

Runs == {FirstRun, ReplacementRun}
Keys == IF RelationKey = "logical" THEN {LogicalKey} ELSE Runs
KeyOf(r) == IF RelationKey = "logical" THEN LogicalKey ELSE r
None == "none"
NoRun == "no-run"

LinRef == <<"lin", LogicalKey>>
RunRef(r) == <<"run", r>>
RelRef(k) == <<"rel", k>>
CRef(c) == <<"crun", c>>
LockRefs == {LinRef} \cup {RunRef(r) : r \in Runs} \cup {RelRef(k) : k \in Keys}
            \cup {CRef(c) : c \in Children}

RowStates == {"absent", "Publishing", "Dispatched", "ended"}
Open(st) == st \in {"Publishing", "Dispatched"}
TxKinds == {"none", "spawn", "insert", "endU", "endS", "spend", "wait"}
NoTx == [kind |-> "none", st |-> "none", child |-> None, a |-> NoRun, k |-> LogicalKey,
         pf |-> 0, pst |-> "absent", rem |-> 0, com |-> 0, ep |-> 0, cf |-> 0, ok |-> FALSE,
         ss |-> FALSE]
NoHold == [run |-> NoRun, fence |-> 0]

VARIABLES
    prun,                  \* durable: each generation's run ref (state, fence, remaining budget)
    active,                \* durable: the lineage's active run
    rel,                   \* durable: the relation ref of each key
    row,                   \* durable: the relation rows
    crun,                  \* durable: each child's run ref
    lx, ls,                \* durable while held: exclusive holder and shared holders of each ref
    hp,                    \* local: the parent attempt a process holds (run, fence)
    hc,                    \* local: the child attempts a process holds (fence)
    tx,                    \* local: the transaction in flight and what it read
    endCount,              \* ghost: end writes applied to each child's row
    debits, spent,         \* ghost, never decreased: budget granted to children, spent by the parent
    staleWrite,            \* ghost: a fenced write committed while its writer's fence was not current
    staleSerial,           \* ghost: the same, judged at the write's statement (a serialisable reading)
    writeAfterClose,       \* ghost: a row was inserted or advanced in a closed relation
    attachFinished,        \* ghost: a child was attached while the parent was not running
    orphan,                \* ghost: a child run was created whose row was already ended
    budgetUp,              \* ghost: a write raised the parent's remaining budget
    lostWake,              \* ghost: a wait committed on an epoch that had already moved
    closeWithOpen,         \* ghost: the relation closed with a row open
    endOnClosed,           \* ghost: an end applied on a closed relation
    spawnDuringTakeover,   \* ghost: a parent takeover while a spawn had read
    staleEndRefused        \* ghost: a standalone end by a superseded child attempt was refused

vars == <<prun, active, rel, row, crun, lx, ls, hp, hc, tx, endCount, debits, spent,
          staleWrite, staleSerial, writeAfterClose, attachFinished, orphan, budgetUp, lostWake,
          closeWithOpen, endOnClosed, spawnDuringTakeover, staleEndRefused>>
ghosts == <<endCount, debits, spent, staleWrite, staleSerial, writeAfterClose, attachFinished, orphan,
            budgetUp, lostWake, closeWithOpen, endOnClosed, spawnDuringTakeover, staleEndRefused>>

Init ==
    /\ prun = [r \in Runs |-> IF r = FirstRun
                              THEN [st |-> "Running", fence |-> 1, rem |-> BudgetInit]
                              ELSE [st |-> "absent", fence |-> 0, rem |-> 0]]
    /\ active = FirstRun
    /\ rel = [k \in Keys |-> [epoch |-> 0, count |-> 0, open |-> 0, committed |-> 0, closed |-> FALSE]]
    /\ row = [k \in Keys |-> [c \in Children |-> [st |-> "absent", ord |-> 0]]]
    /\ crun = [c \in Children |-> [exists |-> FALSE, fence |-> 0, done |-> FALSE]]
    /\ lx = [x \in LockRefs |-> None]
    /\ ls = [x \in LockRefs |-> {}]
    /\ hp = [p \in Procs |-> IF p = CHOOSE q \in Procs : TRUE
                             THEN [run |-> FirstRun, fence |-> 1] ELSE NoHold]
    /\ hc = [p \in Procs |-> [c \in Children |-> 0]]
    /\ tx = [p \in Procs |-> NoTx]
    /\ endCount = [c \in Children |-> 0]
    /\ debits = 0 /\ spent = 0
    /\ staleWrite = FALSE /\ staleSerial = FALSE /\ writeAfterClose = FALSE /\ attachFinished = FALSE
    /\ orphan = FALSE /\ budgetUp = FALSE /\ lostWake = FALSE /\ closeWithOpen = FALSE
    /\ endOnClosed = FALSE /\ spawnDuringTakeover = FALSE /\ staleEndRefused = FALSE

-----------------------------------------------------------------------------
(* Locks.                                                                   *)

CanLock(p, needs) ==
    \A n \in needs : lx[n[1]] \in {None, p} /\ (n[2] = "X" => ls[n[1]] \subseteq {p})
TakeLocks(p, needs) ==
    /\ lx' = [x \in LockRefs |-> IF <<x, "X">> \in needs THEN p ELSE lx[x]]
    /\ ls' = [x \in LockRefs |-> IF <<x, "S">> \in needs THEN ls[x] \cup {p} ELSE ls[x]]
Release(p) ==
    /\ lx' = [x \in LockRefs |-> IF lx[x] = p THEN None ELSE lx[x]]
    /\ ls' = [x \in LockRefs |-> ls[x] \ {p}]

(* The parent fence check a parent-fenced write makes (:862, :975). *)
ParentFenceOK(p, a, f) == f = hp[p].fence /\ (ParentComparesRun => a = hp[p].run)
(* The writer is the current parent attempt at this moment. *)
ParentCurrent(p) == hp[p].run = active /\ hp[p].fence = prun[active].fence

GuardOf(kind) ==
    CASE kind \in {"spawn", "insert"} -> SpawnGuard
      [] kind \in {"endU", "endS"}    -> EndGuard
      [] OTHER                        -> ParentReadGuard

Has(a) == a \in Actors

-----------------------------------------------------------------------------
(* Reads: take the locks and read.                                          *)

(* A spawn (the child's initial publication, which creates the child's run,
   transition_validator.h:1567-1581) or a standalone insert of a Publishing
   row by the parent's process. The parent is the lineage's active run
   (:798-806). *)
SpawnRead(p, c, kind) ==
    LET a == active  k == KeyOf(active)
        needs == {<<RelRef(k), "X">>} \cup
                 (IF SpawnGuard = "lock" THEN {<<LinRef, "S">>, <<RunRef(a), "S">>} ELSE {})
    IN
    /\ Has(kind) /\ tx[p].kind = "none" /\ hp[p].run # NoRun
    /\ (kind = "spawn" => ~crun[c].exists)
    /\ CanLock(p, needs) /\ TakeLocks(p, needs)
    /\ tx' = [tx EXCEPT ![p] = [NoTx EXCEPT !.kind = kind, !.st = "read", !.child = c, !.a = a,
                                 !.k = k, !.pf = prun[a].fence, !.pst = prun[a].st,
                                 !.rem = prun[a].rem, !.com = rel[k].committed,
                                 !.ok = ParentFenceOK(p, a, prun[a].fence)]]
    /\ UNCHANGED <<prun, active, rel, row, crun, hp, hc, ghosts>>

(* The parent's process ends a row that was never started (no child run):
   it compares the parent's fence (:973-976). *)
EndUnstartedRead(p, c) ==
    LET a == active  k == KeyOf(active)
        needs == {<<RelRef(k), "X">>} \cup
                 (IF EndGuard = "lock" THEN {<<LinRef, "S">>, <<RunRef(a), "S">>} ELSE {})
    IN
    /\ Has("endUnstarted") /\ tx[p].kind = "none" /\ hp[p].run # NoRun
    /\ row[k][c].st = "Publishing" /\ ~crun[c].exists
    /\ CanLock(p, needs) /\ TakeLocks(p, needs)
    /\ tx' = [tx EXCEPT ![p] = [NoTx EXCEPT !.kind = "endU", !.st = "read", !.child = c, !.a = a,
                                 !.k = k, !.pf = prun[a].fence,
                                 !.ok = ParentFenceOK(p, a, prun[a].fence)]]
    /\ UNCHANGED <<prun, active, rel, row, crun, hp, hc, ghosts>>

(* A child's standalone end: the writer's run ref is read and its fence
   compared with the fence the writer holds (:965-969). *)
StandaloneEndRead(p, c) ==
    LET k == KeyOf(active)
        needs == {<<RelRef(k), "X">>} \cup (IF EndGuard = "lock" THEN {<<CRef(c), "S">>} ELSE {})
    IN
    /\ Has("standaloneEnd") /\ tx[p].kind = "none" /\ hc[p][c] > 0 /\ crun[c].exists
    /\ CanLock(p, needs) /\ TakeLocks(p, needs)
    /\ tx' = [tx EXCEPT ![p] = [NoTx EXCEPT !.kind = "endS", !.st = "read", !.child = c, !.k = k,
                                 !.cf = crun[c].fence, !.ok = (crun[c].fence = hc[p][c])]]
    /\ UNCHANGED <<prun, active, rel, row, crun, hp, hc, ghosts>>

(* The parent's own publication: it moves its run ref and reads the relation
   ref (the spend's funding check, :1391-1412; the wait's epoch guard,
   :1563-1566). *)
ParentRead(p, kind) ==
    LET r == hp[p].run  k == KeyOf(hp[p].run)
        needs == {<<RunRef(r), "X">>} \cup
                 (IF ParentReadGuard = "lock" THEN {<<RelRef(k), "S">>} ELSE {})
    IN
    /\ Has(kind) /\ kind \in {"spend", "wait"} /\ tx[p].kind = "none" /\ r # NoRun
    /\ prun[r].st = "Running" /\ (kind = "spend" => prun[r].rem > 0)
    /\ CanLock(p, needs) /\ TakeLocks(p, needs)
    /\ tx' = [tx EXCEPT ![p] = [NoTx EXCEPT !.kind = kind, !.st = "read", !.a = r, !.k = k,
                                 !.com = rel[k].committed, !.ep = rel[k].epoch]]
    /\ UNCHANGED <<prun, active, rel, row, crun, hp, hc, ghosts>>

(* The write's statement under "predicate": the value read must still be the
   current one. The statement and COMMIT are separate steps. *)
StillCurrent(p) ==
    LET t == tx[p] IN
    CASE t.kind \in {"spawn", "insert", "endU"} ->
              active = t.a /\ prun[t.a].fence = t.pf /\ ParentFenceOK(p, t.a, prun[t.a].fence)
                /\ (t.kind # "endU" => (prun[t.a].st = t.pst /\ prun[t.a].rem = t.rem))
      [] t.kind = "endS" -> crun[t.child].fence = t.cf /\ crun[t.child].fence = hc[p][t.child]
      [] t.kind = "spend" -> rel[t.k].committed = t.com
      [] t.kind = "wait" -> rel[t.k].epoch = t.ep
      [] OTHER -> FALSE

(* The writer is the current holder of the ref that fences it. *)
WriterCurrent(p) ==
    IF tx[p].kind = "endS" THEN hc[p][tx[p].child] = crun[tx[p].child].fence ELSE ParentCurrent(p)

(* The statement records whether its writer was current when it ran (ss),
   for NoStaleWriteSerial. *)
Statement(p) ==
    /\ tx[p].st = "read" /\ GuardOf(tx[p].kind) = "predicate"
    /\ IF StillCurrent(p)
       THEN /\ tx' = [tx EXCEPT ![p].st = "stmt", ![p].ok = TRUE,
                                ![p].ss = (tx[p].kind \in {"spawn", "insert", "endU", "endS"}
                                           /\ ~WriterCurrent(p))]
            /\ UNCHANGED <<lx, ls>>
       ELSE /\ tx' = [tx EXCEPT ![p] = NoTx]
            /\ Release(p)
    /\ UNCHANGED <<prun, active, rel, row, crun, hp, hc, ghosts>>

ReadyToCommit(p) ==
    IF GuardOf(tx[p].kind) = "predicate" THEN tx[p].st = "stmt" ELSE tx[p].st = "read"

(* The fence check that decides the write. *)
FenceDecides(p) == GuardOf(tx[p].kind) = "none" \/ tx[p].ok

-----------------------------------------------------------------------------
(* Commits.                                                                 *)

Finish(p) == /\ tx' = [tx EXCEPT ![p] = NoTx] /\ Release(p)

RelBump(k, nOpen, dCount, dCom, close) ==
    rel' = [rel EXCEPT ![k] = [epoch |-> rel[k].epoch + 1, count |-> rel[k].count + dCount,
                               open |-> nOpen,
                               committed |-> rel[k].committed + dCom,
                               closed |-> rel[k].closed \/ close]]

(* plan_relation_insert (:844-912), from what was read. *)
SpawnCommit(p) ==
    LET t == tx[p]  k == t.k  c == t.child  rw == row[k][c]
        create == t.kind = "spawn"
        room == rel[k].epoch < MaxEpoch
        closedRefuses == SpawnAdmission \in {"both", "closed"} /\ rel[k].closed
        stateRefuses == SpawnAdmission \in {"both", "state"} /\ t.pst # "Running"
        refuse == ~FenceDecides(p)
                  \/ (rw.st = "absent" /\ (closedRefuses \/ stateRefuses \/ t.com + 1 > t.rem \/ ~room))
                  \/ (rw.st = "Publishing" /\ create /\ (closedRefuses \/ stateRefuses \/ ~room))
                  \/ (rw.st = "ended" /\ create /\ SpawnRefusesEndedRow)
        insert == rw.st = "absent"
        advance == rw.st = "Publishing" /\ create
        childRun == create /\ ~refuse
    IN
    /\ t.kind \in {"spawn", "insert"} /\ ReadyToCommit(p)
    /\ IF refuse
       THEN UNCHANGED <<rel, row, crun, hc, debits, staleWrite, staleSerial, writeAfterClose,
                        attachFinished, orphan>>
       ELSE /\ IF insert
               THEN /\ RelBump(k, rel[k].open + 1, 1, 1, FALSE)
                    /\ row' = [row EXCEPT ![k][c] = [st |-> IF create THEN "Dispatched" ELSE "Publishing",
                                                     ord |-> rel[k].count + 1]]
                    /\ debits' = debits + 1
               ELSE IF advance
               THEN /\ RelBump(k, rel[k].open, 0, 0, FALSE)
                    /\ row' = [row EXCEPT ![k][c].st = "Dispatched"]
                    /\ UNCHANGED debits
               ELSE UNCHANGED <<rel, row, debits>>   \* relation_present: no relation write
            /\ staleWrite' = (staleWrite \/ ((insert \/ advance) /\ ~ParentCurrent(p)))
            \* Judged at the write's statement: for "predicate" that is Statement;
            \* otherwise the commit is the statement.
            /\ staleSerial' = (staleSerial \/
                  ((insert \/ advance) /\ IF SpawnGuard = "predicate" THEN t.ss ELSE ~ParentCurrent(p)))
            /\ writeAfterClose' = (writeAfterClose \/ ((insert \/ advance) /\ rel[k].closed))
            /\ attachFinished' = (attachFinished \/ ((insert \/ advance) /\ prun[active].st # "Running"))
            /\ orphan' = (orphan \/ (childRun /\ rw.st = "ended"))
            /\ crun' = IF childRun THEN [crun EXCEPT ![c] = [exists |-> TRUE, fence |-> 1, done |-> FALSE]]
                       ELSE crun
            /\ hc' = IF childRun THEN [hc EXCEPT ![p][c] = 1] ELSE hc
    /\ Finish(p)
    /\ UNCHANGED <<prun, active, hp, endCount, spent, budgetUp, lostWake, closeWithOpen,
                   endOnClosed, spawnDuringTakeover, staleEndRefused>>

(* plan_relation_update for an end (:929-1004): the row must be open; the
   end applies on a closed relation too. *)
EndCommit(p) ==
    LET t == tx[p]  k == t.k  c == t.child  rw == row[k][c]
        writerCurrent == IF t.kind = "endU" THEN ParentCurrent(p) ELSE hc[p][c] = crun[c].fence
        apply == FenceDecides(p) /\ (RowOpenCheck => Open(rw.st)) /\ rel[k].epoch < MaxEpoch
    IN
    /\ t.kind \in {"endU", "endS"} /\ ReadyToCommit(p)
    /\ IF apply
       THEN /\ RelBump(k, IF Open(rw.st) THEN rel[k].open - 1 ELSE rel[k].open, 0, 0, FALSE)
            /\ row' = [row EXCEPT ![k][c].st = "ended"]
            /\ endCount' = [endCount EXCEPT ![c] = endCount[c] + 1]
            /\ staleWrite' = (staleWrite \/ ~writerCurrent)
            /\ staleSerial' = (staleSerial \/ (IF EndGuard = "predicate" THEN t.ss ELSE ~writerCurrent))
            /\ endOnClosed' = (endOnClosed \/ rel[k].closed)
            /\ UNCHANGED staleEndRefused
       ELSE /\ UNCHANGED <<rel, row, endCount, staleWrite, staleSerial, endOnClosed>>
            /\ staleEndRefused' = (staleEndRefused \/ (t.kind = "endS" /\ Open(rw.st) /\ ~t.ok))
    /\ Finish(p)
    /\ UNCHANGED <<prun, active, crun, hp, hc, debits, spent, writeAfterClose, attachFinished,
                   orphan, budgetUp, lostWake, closeWithOpen, spawnDuringTakeover>>

(* The parent's spend or wait commits on its own run ref, whose fence its own
   compare-and-swap checks. *)
ParentCommit(p) ==
    LET t == tx[p]  r == t.a  k == t.k
        \* A lineage run's publication binds the current lineage head
        \* (transition_validator.h:1423-1445): a superseded generation's is refused.
        mine == hp[p].run = r /\ r = active /\ hp[p].fence = prun[r].fence /\ prun[r].st = "Running"
        funded == prun[r].rem - 1 >= t.com
    IN
    /\ t.kind \in {"spend", "wait"} /\ ReadyToCommit(p)
    /\ IF t.kind = "spend"
       THEN IF mine /\ prun[r].rem > 0 /\ funded
            THEN /\ prun' = [prun EXCEPT ![r].rem = prun[r].rem - 1]
                 /\ spent' = spent + 1
                 /\ UNCHANGED lostWake
            ELSE UNCHANGED <<prun, spent, lostWake>>
       ELSE /\ UNCHANGED <<prun, spent>>
            /\ lostWake' = (lostWake \/ (mine /\ rel[k].epoch # t.ep))
    /\ Finish(p)
    /\ UNCHANGED <<active, rel, row, crun, hp, hc, endCount, debits, staleWrite, staleSerial,
                   writeAfterClose, attachFinished, orphan, budgetUp, closeWithOpen,
                   endOnClosed, spawnDuringTakeover, staleEndRefused>>

(* A transaction gives up and releases its locks. *)
Abort(p) ==
    /\ tx[p].kind # "none"
    /\ Finish(p)
    /\ UNCHANGED <<prun, active, rel, row, crun, hp, hc, ghosts>>

-----------------------------------------------------------------------------
(* One-step writers: they lock what they move, read it and write it.        *)

(* The child's final publication carries its completion: the child's own
   run CAS checks its fence; the relation part is skipped when the row is
   not open (:1582-1595). *)
ChildEnd(p, c) ==
    LET k == KeyOf(active)  rw == row[k][c]
        apply == (RowOpenCheck => Open(rw.st)) /\ rw.st # "absent" /\ rel[k].epoch < MaxEpoch
    IN
    /\ Has("childEnd") /\ tx[p].kind = "none"
    /\ crun[c].exists /\ ~crun[c].done /\ hc[p][c] = crun[c].fence
    /\ CanLock(p, {<<CRef(c), "X">>, <<RelRef(k), "X">>})
    /\ crun' = [crun EXCEPT ![c].done = TRUE]
    /\ IF apply
       THEN /\ RelBump(k, IF Open(rw.st) THEN rel[k].open - 1 ELSE rel[k].open, 0, 0, FALSE)
            /\ row' = [row EXCEPT ![k][c].st = "ended"]
            /\ endCount' = [endCount EXCEPT ![c] = endCount[c] + 1]
            /\ endOnClosed' = (endOnClosed \/ rel[k].closed)
       ELSE UNCHANGED <<rel, row, endCount, endOnClosed>>
    /\ UNCHANGED <<prun, active, lx, ls, hp, hc, tx, debits, spent, staleWrite, staleSerial,
                   writeAfterClose, attachFinished, orphan, budgetUp, lostWake, closeWithOpen,
                   spawnDuringTakeover, staleEndRefused>>

ChildTakeover(p, c) ==
    /\ Has("childTakeover") /\ tx[p].kind = "none"
    /\ crun[c].exists /\ ~crun[c].done /\ crun[c].fence < MaxFence
    /\ CanLock(p, {<<CRef(c), "X">>})
    /\ crun' = [crun EXCEPT ![c].fence = crun[c].fence + 1]
    /\ hc' = [hc EXCEPT ![p][c] = crun[c].fence + 1]
    /\ UNCHANGED <<prun, active, rel, row, lx, ls, hp, tx, ghosts>>

(* A parent takeover moves the active run's ref and the lineage. *)
ParentTakeover(p) ==
    LET a == active IN
    /\ Has("parentTakeover") /\ tx[p].kind = "none"
    /\ prun[a].st = "Running" /\ prun[a].fence < MaxFence
    /\ CanLock(p, {<<LinRef, "X">>, <<RunRef(a), "X">>})
    /\ prun' = [prun EXCEPT ![a].fence = prun[a].fence + 1]
    /\ hp' = [hp EXCEPT ![p] = [run |-> a, fence |-> prun[a].fence + 1]]
    /\ spawnDuringTakeover' = (spawnDuringTakeover \/
          \E q \in Procs \ {p} : tx[q].kind \in {"spawn", "insert"})
    /\ UNCHANGED <<active, rel, row, crun, lx, ls, hc, tx, endCount, debits, spent,
                   staleWrite, staleSerial, writeAfterClose, attachFinished, orphan, budgetUp, lostWake,
                   closeWithOpen, endOnClosed, staleEndRefused>>

(* A replacement: a new generation, the same logical key. The source stays
   Running with its fence (replacement.cpp:322); the new run's remaining
   budget is re-derived from the source's (:337-344). *)
Replace(p) ==
    LET src == FirstRun  dst == ReplacementRun
        nrem == IF ReplaceKeepsBudget THEN prun[src].rem ELSE BudgetInit
    IN
    /\ Has("replace") /\ tx[p].kind = "none" /\ active = src
    /\ hp[p].run = src /\ hp[p].fence = prun[src].fence /\ prun[src].st = "Running"
    /\ prun[dst].st = "absent"
    /\ CanLock(p, {<<LinRef, "X">>, <<RunRef(src), "X">>, <<RelRef(KeyOf(src)), "X">>})
    /\ prun' = [prun EXCEPT ![dst] = [st |-> "Running", fence |-> 1, rem |-> nrem]]
    /\ active' = dst
    /\ hp' = [hp EXCEPT ![p] = [run |-> dst, fence |-> 1]]
    /\ budgetUp' = (budgetUp \/ nrem > prun[src].rem)
    /\ UNCHANGED <<rel, row, crun, lx, ls, hc, tx, endCount, debits, spent, staleWrite, staleSerial,
                   writeAfterClose, attachFinished, orphan, lostWake, closeWithOpen,
                   endOnClosed, spawnDuringTakeover, staleEndRefused>>

(* The parent's final publication: it closes its relation head whatever its
   open count (plan_relation_close, :1007-1017; :1596-1598). *)
FinishParent(p) ==
    LET r == hp[p].run  k == KeyOf(hp[p].run)
        closes == rel[k].count > 0 /\ ~rel[k].closed /\ rel[k].epoch < MaxEpoch
    IN
    /\ Has("finish") /\ tx[p].kind = "none" /\ r # NoRun /\ r = active
    /\ prun[r].st = "Running" /\ hp[p].fence = prun[r].fence
    /\ CanLock(p, {<<RunRef(r), "X">>, <<RelRef(k), "X">>})
    /\ prun' = [prun EXCEPT ![r].st = "Final"]
    /\ IF closes THEN RelBump(k, rel[k].open, 0, 0, TRUE) ELSE UNCHANGED rel
    /\ closeWithOpen' = (closeWithOpen \/ (closes /\ rel[k].open > 0))
    /\ UNCHANGED <<active, row, crun, lx, ls, hp, hc, tx, endCount, debits, spent,
                   staleWrite, staleSerial, writeAfterClose, attachFinished, orphan, budgetUp, lostWake,
                   endOnClosed, spawnDuringTakeover, staleEndRefused>>

(* Another coroutine of the same parent attempt (the child's control that
   publishes the spawn) holds the same run and fence. *)
ShareParent(p, q) ==
    /\ Has("share") /\ p # q /\ hp[p].run # NoRun /\ hp[q].run = NoRun
    /\ hp' = [hp EXCEPT ![q] = hp[p]]
    /\ UNCHANGED <<prun, active, rel, row, crun, lx, ls, hc, tx, ghosts>>

(* A crash erases this process's local state and aborts its transaction. *)
Crash(p) ==
    /\ Has("crash")
    /\ hp' = [hp EXCEPT ![p] = NoHold]
    /\ hc' = [hc EXCEPT ![p] = [c \in Children |-> 0]]
    /\ tx' = [tx EXCEPT ![p] = NoTx]
    /\ Release(p)
    /\ UNCHANGED <<prun, active, rel, row, crun, ghosts>>

Next ==
    \/ \E p \in Procs, c \in Children :
          \/ SpawnRead(p, c, "spawn") \/ SpawnRead(p, c, "insert")
          \/ EndUnstartedRead(p, c) \/ StandaloneEndRead(p, c)
          \/ ChildEnd(p, c) \/ ChildTakeover(p, c)
    \/ \E p, q \in Procs : ShareParent(p, q)
    \/ \E p \in Procs :
          \/ ParentRead(p, "spend") \/ ParentRead(p, "wait")
          \/ Statement(p) \/ SpawnCommit(p) \/ EndCommit(p) \/ ParentCommit(p) \/ Abort(p)
          \/ ParentTakeover(p) \/ Replace(p) \/ FinishParent(p) \/ Crash(p)

Spec == Init /\ [][Next]_vars

-----------------------------------------------------------------------------
TypeOK ==
    /\ prun \in [Runs -> [st : {"absent", "Running", "Final"}, fence : 0..MaxFence,
                          rem : 0..BudgetInit]]
    /\ active \in Runs
    /\ rel \in [Keys -> [epoch : 0..MaxEpoch, count : 0..Cardinality(Children),
                         open : 0..Cardinality(Children), committed : 0..(2 * BudgetInit),
                         closed : BOOLEAN]]
    /\ row \in [Keys -> [Children -> [st : RowStates, ord : 0..Cardinality(Children)]]]
    /\ crun \in [Children -> [exists : BOOLEAN, fence : 0..MaxFence, done : BOOLEAN]]
    /\ lx \in [LockRefs -> Procs \cup {None}]
    /\ ls \in [LockRefs -> SUBSET Procs]
    /\ hp \in [Procs -> [run : Runs \cup {NoRun}, fence : 0..MaxFence]]
    /\ hc \in [Procs -> [Children -> 0..MaxFence]]
    /\ \A p \in Procs : tx[p].kind \in TxKinds
    /\ endCount \in [Children -> 0..3]
    /\ debits \in 0..(2 * BudgetInit) /\ spent \in 0..(2 * BudgetInit)

-----------------------------------------------------------------------------
(* Invariants.                                                              *)

(* No relation row is written, and no child attached or ended, by a writer
   whose fence is not, at its commit, the fence of the ref that fences it:
   the active parent generation for a spawn, an insert or the end of an
   unstarted row; the child's run for a child's end. *)
NoStaleWrite == ~staleWrite

(* The same, judged when the write's statement ran (for a validated read,
   the statement that compared it; otherwise the commit). It does not imply
   serialisability: gap_validated_write_skew keeps it and is not
   serialisable. *)
NoStaleWriteSerial == ~staleSerial

(* Every row is ended at most once, and the open count is the number of
   open rows, on a closed relation too. *)
ExactlyOnceEnd ==
    /\ \A c \in Children : endCount[c] <= 1
    /\ \A k \in Keys : rel[k].open = Cardinality({c \in Children : Open(row[k][c].st)})

(* No row is inserted or advanced in a closed relation, and none is attached
   to a parent that is not running. *)
NoWriteAfterClose == ~writeAfterClose /\ ~attachFinished

(* The parent's budget: nothing raises its remaining budget, and what it
   spent plus what its children were granted never exceeds the initial
   budget. *)
BudgetNeverIncreases == ~budgetUp /\ debits + spent <= BudgetInit

(* The children's grants stay within the parent's remaining budget. *)
ChildrenFunded == rel[KeyOf(active)].committed <= prun[active].rem

(* No child run is created whose relation row is already ended. *)
NoOrphanChild == ~orphan

(* A wait's epoch guard held at its commit. *)
WakeOwed == ~lostWake

-----------------------------------------------------------------------------
(* Probes, expected to be violated.                                         *)

P_CloseWithOpenRow == ~closeWithOpen
P_EndAppliedOnClosedHead == ~endOnClosed
P_SpawnDuringParentTakeover == ~spawnDuringTakeover
P_StaleEndRefused == ~staleEndRefused
=============================================================================
