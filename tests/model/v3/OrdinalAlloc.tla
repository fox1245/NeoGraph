---------------------------- MODULE OrdinalAlloc ----------------------------
(***************************************************************************)
(* Record format v3: allocating run ordinals in the store that locks rows  *)
(* (design 4.4: an identity column; INSERT ... ON CONFLICT (owner, run id)  *)
(* DO NOTHING, then a read-back of the row).                                *)
(*                                                                          *)
(* The insert runs inside the writer's transaction. It draws the next value *)
(* of the identity sequence even when it conflicts (a sequence is not       *)
(* rolled back). When another transaction has inserted the same run id and  *)
(* not committed, the insert waits for it; if that one commits, the insert  *)
(* does nothing and returns no row; if it rolls back, the insert proceeds.  *)
(* A transaction that inserted holds the uncommitted row until it commits   *)
(* or rolls back. Two kinds of writer: a create (the run's first            *)
(* publication, which also writes the run's ref and then locks its          *)
(* parent's relation ref, as a spawn does) and a standalone row insert by   *)
(* the parent's process (it locks the relation ref and needs the child's    *)
(* ordinal).                                                                *)
(*                                                                          *)
(* Switches:                                                                *)
(*  OrdinalReadBack  the writer reads the row back; off, it takes RETURNING  *)
(*                   when it inserted and its drawn value when it did not   *)
(*  CacheAtCommit    a process caches an ordinal only after COMMIT; off, at *)
(*                   the read-back                                          *)
(*  OrdinalsFirst    every writer allocates its ordinals before any ref     *)
(*                   lock; off, the row insert allocates after the          *)
(*                   relation lock                                          *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS Procs, Runs, MaxOrd, OrdinalReadBack, CacheAtCommit, OrdinalsFirst

ASSUME MaxOrd \in 1..6
None == "none"
NoTx == [kind |-> "none", run |-> None, st |-> "none", drawn |-> 0, ret |-> 0, ord |-> 0]

VARIABLES
    ordRow,      \* durable: each run id's committed ordinal (0: no row)
    pend,        \* durable while open: an uncommitted inserted row (holder, ordinal)
    seqNext,     \* durable: the identity sequence's last value
    refExists,   \* durable: the run's ref exists
    relHolder,   \* durable while held: the holder of the parent's relation ref lock
    tx,          \* local: each process's transaction
    cache        \* local: each process's ordinal cache

vars == <<ordRow, pend, seqNext, refExists, relHolder, tx, cache>>

Init ==
    /\ ordRow = [r \in Runs |-> 0]
    /\ pend = [r \in Runs |-> [holder |-> None, ord |-> 0]]
    /\ seqNext = 0
    /\ refExists = [r \in Runs |-> FALSE]
    /\ relHolder = None
    /\ tx = [p \in Procs |-> NoTx]
    /\ cache = [p \in Procs |-> [r \in Runs |-> 0]]

(* The steps of each kind, in order. *)
Steps(kind) ==
    IF kind = "create" \/ OrdinalsFirst
    THEN <<"insert", "read", "lockRel", "commit">>
    ELSE <<"lockRel", "insert", "read", "commit">>

StepAfter(kind, st) ==
    LET s == Steps(kind) IN
    IF st = "start" THEN s[1]
    ELSE CHOOSE x \in {s[i + 1] : i \in {j \in 1..3 : s[j] = st}} : TRUE

Begin(p, kind, r) ==
    /\ tx[p].kind = "none"
    /\ (kind = "create" => ~refExists[r])
    /\ tx' = [tx EXCEPT ![p] = [NoTx EXCEPT !.kind = kind, !.run = r, !.st = Steps(kind)[1]]]
    /\ UNCHANGED <<ordRow, pend, seqNext, refExists, relHolder, cache>>

(* INSERT ... ON CONFLICT DO NOTHING RETURNING: draws a value; waits while
   another transaction's insert of the run id is uncommitted. *)
Insert(p) ==
    LET r == tx[p].run  d == seqNext + 1 IN
    /\ tx[p].st = "insert" /\ seqNext < MaxOrd
    /\ pend[r].holder \in {None, p}
    /\ seqNext' = d
    /\ IF ordRow[r] = 0 /\ pend[r].holder = None
       THEN /\ pend' = [pend EXCEPT ![r] = [holder |-> p, ord |-> d]]
            /\ tx' = [tx EXCEPT ![p].drawn = d, ![p].ret = d, ![p].st = "read"]
       ELSE /\ UNCHANGED pend
            /\ tx' = [tx EXCEPT ![p].drawn = d, ![p].ret = 0, ![p].st = "read"]
    /\ UNCHANGED <<ordRow, refExists, relHolder, cache>>

(* The ordinal the transaction sees for its run id. *)
Visible(p, r) == IF pend[r].holder = p THEN pend[r].ord ELSE ordRow[r]

ReadBack(p) ==
    LET r == tx[p].run
        o == IF OrdinalReadBack THEN Visible(p, r)
             ELSE IF tx[p].ret # 0 THEN tx[p].ret ELSE tx[p].drawn
    IN
    /\ tx[p].st = "read"
    /\ tx' = [tx EXCEPT ![p].ord = o, ![p].st = StepAfter(tx[p].kind, "read")]
    /\ cache' = IF CacheAtCommit THEN cache ELSE [cache EXCEPT ![p][r] = o]
    /\ UNCHANGED <<ordRow, pend, seqNext, refExists, relHolder>>

LockRel(p) ==
    /\ tx[p].st = "lockRel" /\ relHolder \in {None, p}
    /\ relHolder' = p
    /\ tx' = [tx EXCEPT ![p].st = StepAfter(tx[p].kind, "lockRel")]
    /\ UNCHANGED <<ordRow, pend, seqNext, refExists, cache>>

ReleaseAll(p) ==
    /\ pend' = [r \in Runs |-> IF pend[r].holder = p THEN [holder |-> None, ord |-> 0] ELSE pend[r]]
    /\ relHolder' = IF relHolder = p THEN None ELSE relHolder

Commit(p) ==
    LET r == tx[p].run IN
    /\ tx[p].st = "commit"
    /\ ordRow' = [x \in Runs |-> IF pend[x].holder = p THEN pend[x].ord ELSE ordRow[x]]
    /\ refExists' = IF tx[p].kind = "create" THEN [refExists EXCEPT ![r] = TRUE] ELSE refExists
    /\ cache' = IF CacheAtCommit THEN [cache EXCEPT ![p][r] = tx[p].ord] ELSE cache
    /\ ReleaseAll(p)
    /\ tx' = [tx EXCEPT ![p] = NoTx]
    /\ UNCHANGED seqNext

(* A rollback at any step: the uncommitted row goes; the drawn value is a gap;
   the process keeps what it cached. *)
Abort(p) ==
    /\ tx[p].kind # "none"
    /\ ReleaseAll(p)
    /\ tx' = [tx EXCEPT ![p] = NoTx]
    /\ UNCHANGED <<ordRow, seqNext, refExists, cache>>

Next ==
    \/ \E p \in Procs, k \in {"create", "row"}, r \in Runs : Begin(p, k, r)
    \/ \E p \in Procs : Insert(p) \/ ReadBack(p) \/ LockRel(p) \/ Commit(p) \/ Abort(p)

Spec == Init /\ [][Next]_vars

TypeOK ==
    /\ ordRow \in [Runs -> 0..MaxOrd]
    /\ pend \in [Runs -> [holder : Procs \cup {None}, ord : 0..MaxOrd]]
    /\ seqNext \in 0..MaxOrd
    /\ refExists \in [Runs -> BOOLEAN]
    /\ relHolder \in Procs \cup {None}
    /\ cache \in [Procs -> [Runs -> 0..MaxOrd]]

(* A writer that has its ordinal has the ordinal its run id's row holds (its
   own uncommitted row, or the committed one). *)
OrdinalsReadBack ==
    \A p \in Procs :
        tx[p].st \in {"lockRel", "commit"} /\ tx[p].ord # 0 =>
            tx[p].ord = Visible(p, tx[p].run)

(* A cached ordinal is the committed ordinal of that run id. *)
CacheMatchesCommitted ==
    \A p \in Procs, r \in Runs : cache[p][r] # 0 => cache[p][r] = ordRow[r]

(* A run whose ref exists has its ordinal row. *)
RefHasOrdinal == \A r \in Runs : refExists[r] => ordRow[r] # 0

(* No two transactions wait for each other: an uncommitted insert of a run id
   and the relation ref lock are the two kinds of wait. *)
WaitsFor(p, q) ==
    /\ p # q
    /\ \/ tx[p].st = "insert" /\ pend[tx[p].run].holder = q
       \/ tx[p].st = "lockRel" /\ relHolder = q
NoLockCycle == ~\E p, q \in Procs : WaitsFor(p, q) /\ WaitsFor(q, p)

(* Probe: a writer's insert did nothing because another writer's row won. *)
P_InsertConflict == ~\E p \in Procs : tx[p].st \in {"read", "lockRel", "commit"} /\ tx[p].ret = 0
=============================================================================
