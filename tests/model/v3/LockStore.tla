---------------------------- MODULE LockStore ----------------------------
(***************************************************************************)
(* Record format v3: lock order in the store that locks rows (PostgreSQL). *)
(*                                                                          *)
(* One lock per ref: the parent's lineage ref, one run ref per generation   *)
(* (r1 is the logical run, r2 its replacement), the parent's relation ref,  *)
(* and one run ref per child. A lock is shared (FOR SHARE) or exclusive     *)
(* (FOR UPDATE). A transaction plans its locks from the typed fields of its *)
(* request (publication_plan.h:46-81), so a planned run is named by its     *)
(* logical id. It takes the planned locks one at a time, in the plan's      *)
(* order, then reads. A ref it reads that the plan did not name is locked   *)
(* late, after the planned groups (transition_validator.h:798-805, :1459,   *)
(* :1518-1520; postgres_transition_store.cpp:1065-1069, :1282). It commits  *)
(* and releases, or aborts and releases at any step (a refusal, a deadlock  *)
(* victim).                                                                 *)
(*                                                                          *)
(* Durable values read: the lineage's active run, each run's fence, each    *)
(* child's fence. A takeover raises a fence, a replacement moves the active *)
(* run, a fork moves the lineage's sequence only (design: only a takeover   *)
(* raises a fence).                                                         *)
(*                                                                          *)
(* Switches:                                                                *)
(*  OwnerLock            an owner-scope lock prefixes every plan            *)
(*  PlannedOrder         every writer locks lineage, run, relation; off,    *)
(*                       the takeover and the parent's publication lock     *)
(*                       their run before their lineage, as today's         *)
(*                       sequential path (postgres_transition_store.cpp:    *)
(*                       2544, 2556, 2644; transition_validator.h:1421)     *)
(*  SpawnLocksParent     a spawn plans the parent's lineage and run refs    *)
(*  LineageLock          a spawn plans the parent's lineage ref             *)
(*  LineageReadPoint     an unplanned lineage is read in the first          *)
(*                       statement ("group-statement") or after the run     *)
(*                       lock is held ("after-locks")                       *)
(*  ReadOnlyMode         "X" (FOR UPDATE, today) or "S" (FOR SHARE) for the *)
(*                       refs a writer only reads                           *)
(*  TwoRoundPlan         lineages are locked and read first, and the runs   *)
(*                       they name are planned from that read: no late lock *)
(*  StandalonePlanned    a standalone end plans the run ref it reads before *)
(*                       the relation ref; off, it locks that run late,     *)
(*                       after the relation ref                             *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets, Sequences

CONSTANTS Procs, Children, MaxFence, TxKinds,
          OwnerLock, PlannedOrder, SpawnLocksParent, LineageLock, LineageReadPoint,
          ReadOnlyMode, TwoRoundPlan, StandalonePlanned

ASSUME TxKinds \subseteq {"spawn", "takeover", "publish", "complete", "end", "endU",
                          "childTakeover", "replace", "fork"}
ASSUME LineageReadPoint \in {"group-statement", "after-locks"}
ASSUME ReadOnlyMode \in {"S", "X"}
ASSUME MaxFence \in 1..4

R1 == "r1"
R2 == "r2"
Runs == {R1, R2}
None == "none"
Owner == <<"owner", "o">>
Lin == <<"lin", "L">>
RunRef(r) == <<"run", r>>
Rel == <<"rel", "L">>
CRef(c) == <<"crun", c>>
Refs == {Owner, Lin, Rel} \cup {RunRef(r) : r \in Runs} \cup {CRef(c) : c \in Children}
(* The plan's place-holder for "the run the lineage names", resolved when
   the lineage has been read (TwoRoundPlan). *)
ActiveRef == <<"run", "active">>

L(ref, mode) == <<ref, mode>>
RO == ReadOnlyMode

NoTx == [kind |-> "none", child |-> None, plan |-> <<>>, idx |-> 1, late |-> <<>>,
         lidx |-> 1, phase |-> "none", pr |-> None, ra |-> None, rf |-> 0, rcf |-> 0]

VARIABLES
    lx, ls,           \* durable while held: exclusive holder, shared holders of each ref
    tx,               \* local: each process's transaction, its plan and what it read
    active,           \* durable: the lineage's active run
    fence,            \* durable: each run's fence
    cfence,           \* durable: each child's fence
    lateLock,         \* ghost: a lock was taken outside the plan
    staleRead         \* ghost: a commit whose read set was no longer current

vars == <<lx, ls, tx, active, fence, cfence, lateLock, staleRead>>

Init ==
    /\ lx = [x \in Refs |-> None]
    /\ ls = [x \in Refs |-> {}]
    /\ tx = [p \in Procs |-> NoTx]
    /\ active = R1
    /\ fence = [r \in Runs |-> 1]
    /\ cfence = [c \in Children |-> 1]
    /\ lateLock = FALSE
    /\ staleRead = FALSE

-----------------------------------------------------------------------------
(* Plans from typed fields.                                                 *)

Resolve(ref) == IF ref = ActiveRef THEN RunRef(active) ELSE ref

Ordered(lin, run) == IF PlannedOrder THEN lin \o run ELSE run \o lin

PlanOf(kind, c) ==
    LET body ==
        CASE kind = "spawn" ->
                (IF SpawnLocksParent /\ LineageLock THEN <<L(Lin, RO)>> ELSE <<>>)
                \o (IF SpawnLocksParent
                    THEN <<L(IF TwoRoundPlan /\ LineageLock THEN ActiveRef ELSE RunRef(R1), RO)>>
                    ELSE <<>>)
                \o <<L(Rel, "X")>>
          [] kind = "takeover" -> Ordered(<<L(Lin, "X")>>, <<L(RunRef(active), "X")>>)
          [] kind = "publish"  -> Ordered(<<L(Lin, "X")>>, <<L(RunRef(active), "X")>>) \o <<L(Rel, RO)>>
          [] kind = "complete" -> <<L(CRef(c), "X"), L(Rel, "X")>>
          [] kind = "end" ->
                IF StandalonePlanned THEN <<L(CRef(c), RO), L(Rel, "X")>> ELSE <<L(Rel, "X")>>
          [] kind = "endU" ->
                IF StandalonePlanned THEN <<L(Lin, RO), L(ActiveRef, RO), L(Rel, "X")>> ELSE <<L(Rel, "X")>>
          [] kind = "childTakeover" -> <<L(CRef(c), "X")>>
          [] kind = "replace" ->
                IF TwoRoundPlan THEN <<L(Lin, "X"), L(ActiveRef, "X"), L(Rel, "X")>>
                ELSE <<L(Lin, "X"), L(Rel, "X")>>
          [] kind = "fork" ->
                IF TwoRoundPlan THEN <<L(Lin, "X"), L(ActiveRef, "X")>> ELSE <<L(Lin, "X")>>
          [] OTHER -> <<>>
    IN IF OwnerLock THEN <<L(Owner, "X")>> \o body ELSE body

(* The refs a transaction reads under a lock once its plan is held, when the
   plan did not name them. The run the lineage names is known only now. *)
LateOf(p, ra) ==
    LET t == tx[p]  planned == {Resolve(t.plan[i][1]) : i \in 1..Len(t.plan)} IN
    CASE t.kind = "spawn" /\ SpawnLocksParent /\ RunRef(ra) \notin planned ->
              <<L(RunRef(ra), RO)>>
      [] t.kind = "end" /\ ~StandalonePlanned -> <<L(CRef(t.child), RO)>>
      [] t.kind = "endU" /\ ~StandalonePlanned -> <<L(Lin, RO), L(RunRef(ra), RO)>>
      [] t.kind \in {"replace", "fork"} /\ ~TwoRoundPlan -> <<L(RunRef(ra), "X")>>
      [] OTHER -> <<>>

-----------------------------------------------------------------------------
(* Locks.                                                                   *)

Compatible(p, ref, mode) ==
    /\ lx[ref] \in {None, p}
    /\ (mode = "X" => ls[ref] \subseteq {p})

Grant(p, ref, mode) ==
    IF mode = "X"
    THEN /\ lx' = [lx EXCEPT ![ref] = p] /\ UNCHANGED ls
    ELSE /\ ls' = [ls EXCEPT ![ref] = ls[ref] \cup {p}] /\ UNCHANGED lx

Release(p) ==
    /\ lx' = [x \in Refs |-> IF lx[x] = p THEN None ELSE lx[x]]
    /\ ls' = [x \in Refs |-> ls[x] \ {p}]

NextLock(p) ==
    LET t == tx[p] IN
    IF t.phase = "lock" /\ t.idx <= Len(t.plan) THEN t.plan[t.idx]
    ELSE IF t.phase = "late" /\ t.lidx <= Len(t.late) THEN t.late[t.lidx]
    ELSE L(None, "none")

Waiting(p) ==
    LET n == NextLock(p) IN
    n[1] # None /\ ~Compatible(p, Resolve(n[1]), n[2])

WaitsFor(p, q) ==
    LET n == NextLock(p)  ref == Resolve(n[1]) IN
    /\ p # q /\ Waiting(p)
    /\ (lx[ref] = q \/ (n[2] = "X" /\ q \in ls[ref]))

-----------------------------------------------------------------------------
(* Transactions.                                                            *)

Start(p, kind, c) ==
    /\ kind \in TxKinds /\ tx[p].kind = "none"
    /\ (kind \in {"complete", "end", "endU", "childTakeover"} => c \in Children)
    /\ (kind \notin {"complete", "end", "endU", "childTakeover"} => c = None)
    /\ (kind = "replace" => active = R1)
    /\ (kind = "takeover" => fence[active] < MaxFence)
    /\ (kind = "childTakeover" => cfence[c] < MaxFence)
    \* A spawn that does not lock the lineage reads it unlocked; in the first
    \* statement, before any wait, when LineageReadPoint is "group-statement".
    /\ LET unl == kind = "spawn" /\ ~(SpawnLocksParent /\ LineageLock)
                  /\ LineageReadPoint = "group-statement"
       IN tx' = [tx EXCEPT ![p] = [NoTx EXCEPT !.kind = kind, !.child = c,
                                    !.plan = PlanOf(kind, c), !.phase = "lock",
                                    !.pr = active, !.ra = IF unl THEN active ELSE None]]
    /\ UNCHANGED <<lx, ls, active, fence, cfence, lateLock, staleRead>>

(* Take the next planned lock, or the next late lock. *)
Acquire(p) ==
    LET n == NextLock(p)  ref == Resolve(n[1]) IN
    /\ n[1] # None /\ Compatible(p, ref, n[2])
    /\ Grant(p, ref, n[2])
    /\ tx' = IF tx[p].phase = "lock" THEN [tx EXCEPT ![p].idx = tx[p].idx + 1]
             ELSE [tx EXCEPT ![p].lidx = tx[p].lidx + 1]
    /\ lateLock' = (lateLock \/ tx[p].phase = "late")
    /\ UNCHANGED <<active, fence, cfence, staleRead>>

(* The planned locks are held: read. A lineage that was not read in the first
   statement is read now. The refs the plan did not name are listed as late. *)
Read(p) ==
    LET t == tx[p]  ra == IF t.ra # None THEN t.ra ELSE active IN
    /\ t.phase = "lock" /\ t.idx > Len(t.plan)
    /\ tx' = [tx EXCEPT ![p].phase = "late", ![p].late = LateOf(p, ra), ![p].lidx = 1,
                        ![p].ra = ra]
    /\ UNCHANGED <<lx, ls, active, fence, cfence, lateLock, staleRead>>

(* All locks are held: the reads the commit depends on. *)
FinalRead(p) ==
    LET t == tx[p] IN
    /\ t.phase = "late" /\ t.lidx > Len(t.late)
    /\ tx' = [tx EXCEPT ![p].phase = "commit", ![p].rf = fence[t.ra],
                        ![p].rcf = IF t.child # None THEN cfence[t.child] ELSE 0]
    /\ UNCHANGED <<lx, ls, active, fence, cfence, lateLock, staleRead>>

(* The read set the commit relies on is still the stored state. *)
ReadSetCurrent(p) ==
    LET t == tx[p] IN
    CASE t.kind \in {"spawn", "endU"} -> t.ra = active /\ t.rf = fence[t.ra]
      [] t.kind = "end" -> t.rcf = cfence[t.child]
      [] OTHER -> TRUE

Commit(p) ==
    LET t == tx[p] IN
    /\ t.phase = "commit"
    /\ staleRead' = (staleRead \/ ~ReadSetCurrent(p))
    \* A takeover names its run; it is refused unless that run is still the
    \* lineage's active run (transition_validator.h:1139-1143).
    /\ CASE t.kind = "takeover" ->
              /\ fence' = IF active = t.pr /\ fence[t.pr] < MaxFence
                          THEN [fence EXCEPT ![t.pr] = fence[t.pr] + 1] ELSE fence
              /\ UNCHANGED <<active, cfence>>
         [] t.kind = "childTakeover" ->
              /\ cfence' = IF cfence[t.child] < MaxFence
                           THEN [cfence EXCEPT ![t.child] = cfence[t.child] + 1] ELSE cfence
              /\ UNCHANGED <<active, fence>>
         [] t.kind = "replace" ->
              /\ active' = R2
              /\ UNCHANGED <<fence, cfence>>
         [] OTHER -> UNCHANGED <<active, fence, cfence>>
    /\ tx' = [tx EXCEPT ![p] = NoTx]
    /\ Release(p)
    /\ UNCHANGED lateLock

Abort(p) ==
    /\ tx[p].kind # "none"
    /\ tx' = [tx EXCEPT ![p] = NoTx]
    /\ Release(p)
    /\ UNCHANGED <<active, fence, cfence, lateLock, staleRead>>

Next ==
    \/ \E p \in Procs, k \in TxKinds, c \in Children \cup {None} : Start(p, k, c)
    \/ \E p \in Procs : Acquire(p) \/ Read(p) \/ FinalRead(p) \/ Commit(p) \/ Abort(p)

Spec == Init /\ [][Next]_vars

-----------------------------------------------------------------------------
TypeOK ==
    /\ lx \in [Refs -> Procs \cup {None}]
    /\ ls \in [Refs -> SUBSET Procs]
    /\ active \in Runs
    /\ fence \in [Runs -> 1..MaxFence]
    /\ cfence \in [Children -> 1..MaxFence]
    /\ lateLock \in BOOLEAN
    /\ staleRead \in BOOLEAN

(* No set of transactions waits in a cycle: in a non-empty set where every
   member waits for a lock another member holds, there is a cycle. *)
NoLockCycle ==
    ~\E S \in (SUBSET Procs) \ {{}} : \A p \in S : \E q \in S : WaitsFor(p, q)

(* Every locked read is planned: no lock is taken outside the plan (design
   6.0 rule 6: a test requires the late-lock count to be zero). *)
LateLocksZero == ~lateLock

(* What a commit relies on reading (the active run and its fence for a
   parent-fenced write, the child's fence for a child's end) is still stored
   when it commits. *)
NoStaleReadSet == ~staleRead

-----------------------------------------------------------------------------
(* Probes, expected to be violated.                                         *)

(* A takeover waits for a lock a spawn holds. *)
P_TakeoverWaitsOnSpawn ==
    ~\E p, q \in Procs : tx[p].kind = "takeover" /\ tx[q].kind = "spawn" /\ WaitsFor(p, q)
(* A spawn commits under the replacement run. *)
P_SpawnAfterReplacement ==
    ~\E p \in Procs : tx[p].kind = "spawn" /\ tx[p].phase = "commit" /\ tx[p].ra = R2
=============================================================================
