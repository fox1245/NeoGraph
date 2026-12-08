---------------------------- MODULE RefCas ----------------------------
(***************************************************************************)
(* Record format v3, the run stream.                                       *)
(*                                                                         *)
(* One stream per run: immutable segments at sequences 1..n and one ref    *)
(* (sequence n, fence f, head id h). A writer builds its record on the ref *)
(* it read: sequence n + 1, previous id h. The store validates the request *)
(* against the stored ref (the writer's fence first, then the head and the *)
(* bytes), then appends the segment and moves the ref. A takeover is a     *)
(* read by the taker, then a validated commit that writes fence + 1.       *)
(*                                                                         *)
(* A store with sessions (PostgreSQL) can lose the reply of a commit. The  *)
(* old server session then holds its writes and its locks until it ends:   *)
(* it can still commit if COMMIT reached the server, and a signal to       *)
(* terminate it does not stop a COMMIT that is already running. The        *)
(* re-check signals the old session, may wait for it to exit, takes the    *)
(* lock its re-read takes, and decides.                                    *)
(*                                                                         *)
(* Switches, one mechanism each:                                           *)
(*  ValidatorFence       the validator compares the writer's fence with    *)
(*                       the stored fence before anything else             *)
(*  RefReadLocked        the validator's read of the ref and the write are *)
(*                       one critical section (mutex, BEGIN IMMEDIATE, or  *)
(*                       FOR UPDATE); off, the read is a separate step     *)
(*  CasPredicate         the write's statement compares the stored         *)
(*                       sequence and head id with what the validator read *)
(*  CasFence             the write's statement also compares the fence     *)
(*  UniqueKey            the segment key is the record's own sequence and  *)
(*                       is unique; off, the store appends at the stored   *)
(*                       sequence + 1                                      *)
(*  ByteCompare          AlreadyPresent rebuilds and compares the bytes    *)
(*  TakeoverBumpsFence   a takeover writes fence + 1                       *)
(*  TakeoverChecksFence  a takeover's validator compares the expected      *)
(*                       fence and head with the stored ones               *)
(*  RetryAppends         a retry rebuilds its record on the current head   *)
(*                       and appends it although it is stored              *)
(*  SharedRegistry       every write also compares one shared row          *)
(*  CancelWriters        writers that take their fence from the ref they   *)
(*                       read (a cancel from an earlier attempt's handle)  *)
(*  Sessions             the store keeps server sessions                   *)
(*  OwnerLock            every transaction holds the owner-scope lock      *)
(*  RecheckLock          what the re-check's re-read waits on: "owner"     *)
(*                       (the owner-scope lock), "row" (FOR UPDATE on the  *)
(*                       ref row, which locks nothing for an absent row),  *)
(*                       "none"                                            *)
(*  TerminateOnRecheck   the re-check signals the old session first        *)
(*  TerminateWaits       the termination returns only once the old session *)
(*                       has ended                                         *)
(*  DecideFromHead       the re-check reads the store before deciding      *)
(*  DecideRule           "segment-at-s": its record is the segment at its  *)
(*                       sequence or not; "current-head": re-validate the  *)
(*                       request against the current ref                   *)
(*  KeepUnknownObjects   no segment is deleted after an unknown outcome    *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS Runs, Procs, SessIds, P1Jid, P1Bytes, P2Jid, P2Bytes, P3Jid, P3Bytes,
          MaxSeq, MaxFence,
          ValidatorFence, RefReadLocked, CasPredicate, CasFence, UniqueKey,
          ByteCompare, TakeoverBumpsFence, TakeoverChecksFence, RetryAppends,
          SharedRegistry, CancelWriters, Sessions, OwnerLock, RecheckLock,
          TerminateOnRecheck, TerminateWaits, DecideFromHead, DecideRule,
          KeepUnknownObjects

(* Three publication contents. Two share a journal id and differ in bytes. *)
Pubs == {[jid |-> P1Jid, bytes |-> P1Bytes],
         [jid |-> P2Jid, bytes |-> P2Bytes],
         [jid |-> P3Jid, bytes |-> P3Bytes]}
(* A takeover's journal record carries no publication bytes. *)
TakePub == [jid |-> "take", bytes |-> "none"]
NoPub == [jid |-> "none", bytes |-> "none"]

ASSUME MaxSeq \in 1..8
ASSUME MaxFence \in 1..6
ASSUME RecheckLock \in {"owner", "row", "none"}
ASSUME DecideRule \in {"segment-at-s", "current-head"}
ASSUME Cardinality(Pubs) = 3

NoRun == "no-run"
NoSid == "no-sid"
Jids == {p.jid : p \in Pubs} \cup {"take"}
(* A record's id hashes its content, its sequence and its predecessor; the
   pair (content journal id, sequence) stands for it here. *)
JidVals == Jids \X (1..MaxSeq)
NoJid == <<"none", 0>>
JidOf(rec) == <<rec.c.jid, rec.seq>>

Recs == [c : Pubs \cup {TakePub}, seq : 1..MaxSeq, prev : JidVals \cup {NoJid}]
NoRec == [c |-> NoPub, seq |-> 0, prev |-> NoJid]

AttStates == {"idle", "begun", "ready", "validated", "unknown", "retry"}
Kinds == {"none", "owner", "cancel", "create"}
NoAtt == [st |-> "idle", run |-> NoRun, c |-> NoPub, kind |-> "none", fence |-> 0,
          rec |-> NoRec, sid |-> NoSid, signalled |-> FALSE, vreg |-> NoJid,
          vseq |-> 0, vfence |-> 0, vhead |-> NoJid]
NoTView == [valid |-> FALSE, run |-> NoRun, fence |-> 0, head |-> NoJid]
NoSess == [st |-> "idle", run |-> NoRun, rec |-> NoRec, create |-> FALSE,
           wf |-> 0, term |-> FALSE, dec |-> "none"]

VARIABLES
    refSeq, refFence, refHead,         \* durable: the one ref of each run
    seg, segFence, segBy, segBump,     \* durable: segments; the ref fence after each, its writer's fence, takeover or not
    reg,                               \* durable: the shared registry row (only the SharedRegistry switch uses it)
    sess,                              \* durable: server sessions, which outlive the client process
    held,                              \* local: the fence a process holds for each run
    att,                               \* local: the attempt in flight, its built record and its validated read
    tview,                             \* local: a taker's read of the ref
    published,                         \* ghost, never cleared: every (run, sequence, record) answered Published
    decidedPub,                        \* ghost, never cleared: every re-check that decided "published"
    wrongDecision,                     \* ghost: a re-check decided against what was stored when it decided
    lateAfterAbsent,                   \* ghost: a session landed after its writer decided "did not land"
    apBad,                             \* ghost: AlreadyPresent answered with different stored bytes
    crossRunRefusal,                   \* ghost: an update refused on a row outside its own read and move set
    unknownCollected,                  \* ghost: a segment deleted after an unknown outcome
    takeoverBetween,                   \* ghost: a takeover committed while another writer had read the ref
    twoTakers,                         \* ghost: two takers had read the same ref when one committed
    retryAP,                           \* ghost: a retry was answered AlreadyPresent
    commitAfterUnknown,                \* ghost: a session committed after its writer lost the reply
    recheckPublished, recheckAbsent,   \* ghost: the re-check's two deciding outcomes happened
    conflictWhileStored                \* ghost: a re-check answered Conflict while its record was stored

durV == <<refSeq, refFence, refHead, seg, segFence, segBy, segBump, reg, sess>>
segV == <<refSeq, refFence, refHead, seg, segFence, segBy, segBump, reg>>
ghV == <<published, decidedPub, wrongDecision, lateAfterAbsent, apBad, crossRunRefusal,
         unknownCollected, takeoverBetween, twoTakers, retryAP, commitAfterUnknown,
         recheckPublished, recheckAbsent, conflictWhileStored>>
vars == <<durV, held, att, tview, ghV>>

Init ==
    /\ refSeq = [r \in Runs |-> 0]
    /\ refFence = [r \in Runs |-> 0]
    /\ refHead = [r \in Runs |-> NoJid]
    /\ seg = [r \in Runs |-> [i \in 1..MaxSeq |-> NoRec]]
    /\ segFence = [r \in Runs |-> [i \in 1..MaxSeq |-> 0]]
    /\ segBy = [r \in Runs |-> [i \in 1..MaxSeq |-> 0]]
    /\ segBump = [r \in Runs |-> [i \in 1..MaxSeq |-> 0]]
    /\ reg = NoJid
    /\ sess = [i \in SessIds |-> NoSess]
    /\ held = [p \in Procs |-> [r \in Runs |-> 0]]
    /\ att = [p \in Procs |-> NoAtt]
    /\ tview = [p \in Procs |-> NoTView]
    /\ published = {}
    /\ decidedPub = {}
    /\ wrongDecision = FALSE
    /\ lateAfterAbsent = FALSE
    /\ apBad = FALSE
    /\ crossRunRefusal = FALSE
    /\ unknownCollected = FALSE
    /\ takeoverBetween = FALSE
    /\ twoTakers = FALSE
    /\ retryAP = FALSE
    /\ commitAfterUnknown = FALSE
    /\ recheckPublished = FALSE
    /\ recheckAbsent = FALSE
    /\ conflictWhileStored = FALSE

-----------------------------------------------------------------------------
(* Durable helpers.                                                         *)

HeadRec(r) == IF refSeq[r] = 0 THEN NoRec ELSE seg[r][refSeq[r]]
StoredIn(r, c) == \E i \in 1..MaxSeq : seg[r][i].c = c
Stored(r, rec) == rec.seq \in 1..MaxSeq /\ seg[r][rec.seq] = rec

(* The validator (transition_validator.h:1618-1638): the stored fence against
   the writer's fence first, then the exact retry (journal id, then the
   rebuilt bytes and the predecessor), then the expected head. *)
Verdict(r, rec, f) ==
    IF refSeq[r] = 0 THEN (IF rec.seq = 1 THEN "Proceed" ELSE "Conflict")
    ELSE IF ValidatorFence /\ refFence[r] # f THEN "Stale"
    ELSE IF JidOf(rec) = refHead[r]
            /\ (~ByteCompare \/ (HeadRec(r).c = rec.c /\ HeadRec(r).prev = rec.prev))
         THEN "AlreadyPresent"
    ELSE IF rec.prev = refHead[r] /\ rec.seq = refSeq[r] + 1 THEN "Proceed"
    ELSE "Conflict"

(* A live session holds its writes, the owner-scope lock (when the store takes
   it) and the lock of its run's ref row (an update) or a pending unique-key
   insert (a create). Another writer of the run waits for it. *)
Live(i) == sess[i].st \in {"held", "committing"}
Blocked(r) == Sessions /\ \E i \in SessIds : Live(i) /\ (OwnerLock \/ sess[i].run = r)

(* What the re-check's re-read waits for. A FOR UPDATE on an absent ref row
   locks nothing, so a session that is creating the run is not waited for. *)
RecheckMayRead(r) ==
    CASE RecheckLock = "owner" -> ~\E i \in SessIds : Live(i)
      [] RecheckLock = "row"   -> ~\E i \in SessIds : Live(i) /\ sess[i].run = r /\ ~sess[i].create
      [] OTHER                 -> TRUE

(* The segment key: the record's own sequence (unique), or the stored
   sequence + 1 when the key is not the record's. *)
SlotOf(r, rec) == IF UniqueKey THEN rec.seq ELSE refSeq[r] + 1
SlotFree(r, rec) ==
    /\ SlotOf(r, rec) \in 1..MaxSeq
    /\ (UniqueKey => seg[r][rec.seq] = NoRec)

RegOK(p, r) == ~SharedRegistry \/ reg = att[p].vreg

Append(r, i, rec, wf, nf, bump) ==
    /\ refSeq' = [refSeq EXCEPT ![r] = i]
    /\ refFence' = [refFence EXCEPT ![r] = nf]
    /\ refHead' = [refHead EXCEPT ![r] = JidOf(rec)]
    /\ seg' = [seg EXCEPT ![r][i] = rec]
    /\ segFence' = [segFence EXCEPT ![r][i] = nf]
    /\ segBy' = [segBy EXCEPT ![r][i] = wf]
    /\ segBump' = [segBump EXCEPT ![r][i] = bump]
    /\ reg' = IF SharedRegistry THEN <<r, i>> ELSE reg

FenceAfter(r, rec) == IF rec.seq = 1 /\ refSeq[r] = 0 THEN 1 ELSE refFence[r]

-----------------------------------------------------------------------------
(* The writer.                                                              *)

(* A writer starts an attempt: an owner holds a fence for the run; a cancel
   takes its fence from the ref it reads (runtime.cpp:3484-3486); a create is
   the run's initial publication, at sequence 1 with fence 1. *)
BeginAttempt(p, r, c, kind) ==
    /\ att[p].st = "idle"
    /\ ~StoredIn(r, c)
    \* A publication's content is its own attempt's (its events, effects and
    \* records): no other attempt or live session of the run carries it.
    /\ \A q \in Procs : ~(att[q].run = r /\ att[q].c = c)
    /\ \A i \in SessIds : ~(Live(i) /\ sess[i].run = r /\ sess[i].rec.c = c)
    /\ CASE kind = "owner"  -> held[p][r] > 0 /\ refSeq[r] > 0
         [] kind = "cancel" -> CancelWriters /\ refSeq[r] > 0
         [] kind = "create" -> refSeq[r] = 0
         [] OTHER           -> FALSE
    /\ att' = [att EXCEPT ![p] =
          [NoAtt EXCEPT !.st = IF kind = "create" THEN "ready" ELSE "begun",
                        !.run = r, !.c = c, !.kind = kind,
                        !.fence = CASE kind = "owner" -> held[p][r]
                                    [] kind = "create" -> 1
                                    [] OTHER -> 0,
                        !.rec = IF kind = "create"
                                THEN [c |-> c, seq |-> 1, prev |-> NoJid] ELSE NoRec,
                        !.vreg = reg]]
    /\ UNCHANGED <<durV, held, tview, ghV>>

(* The writer reads the ref and builds its record on it. It may read again. *)
ReadRef(p) ==
    LET r == att[p].run IN
    /\ att[p].st \in {"begun", "ready"} /\ att[p].kind \in {"owner", "cancel"}
    /\ refSeq[r] > 0 /\ refSeq[r] < MaxSeq
    /\ att' = [att EXCEPT ![p].st = "ready",
                          ![p].rec = [c |-> att[p].c, seq |-> refSeq[r] + 1, prev |-> refHead[r]],
                          ![p].fence = IF att[p].kind = "cancel" THEN refFence[r] ELSE att[p].fence,
                          ![p].vreg = reg]
    /\ UNCHANGED <<durV, held, tview, ghV>>

Done(p) == att' = [att EXCEPT ![p] = NoAtt]

(* --- the store's validate-and-write, in one critical section ------------- *)

(* Published, acknowledged. *)
PublishAck(p) ==
    LET r == att[p].run  rec == att[p].rec  i == SlotOf(r, rec) IN
    /\ RefReadLocked /\ att[p].st = "ready" /\ ~Blocked(r)
    /\ Verdict(r, rec, att[p].fence) = "Proceed" /\ RegOK(p, r) /\ SlotFree(r, rec)
    /\ Append(r, i, rec, att[p].fence, FenceAfter(r, rec), 0)
    /\ published' = published \cup {<<r, i, rec>>}
    /\ held' = IF att[p].kind = "create" THEN [held EXCEPT ![p][r] = 1] ELSE held
    /\ Done(p)
    /\ UNCHANGED <<sess, tview, decidedPub, wrongDecision, lateAfterAbsent, apBad,
                   crossRunRefusal, unknownCollected, takeoverBetween, twoTakers,
                   retryAP, commitAfterUnknown, recheckPublished, recheckAbsent,
                   conflictWhileStored>>

(* Committed, but the reply is lost: the writer owes a re-check (sessions) or
   a retry (no sessions). *)
PublishLost(p) ==
    LET r == att[p].run  rec == att[p].rec  i == SlotOf(r, rec) IN
    /\ RefReadLocked /\ att[p].st = "ready" /\ ~Blocked(r)
    /\ Verdict(r, rec, att[p].fence) = "Proceed" /\ RegOK(p, r) /\ SlotFree(r, rec)
    /\ Append(r, i, rec, att[p].fence, FenceAfter(r, rec), 0)
    /\ att' = [att EXCEPT ![p].st = IF Sessions THEN "unknown" ELSE "retry"]
    /\ UNCHANGED <<sess, held, tview, ghV>>

(* A store without sessions: the commit did not happen and the reply is lost
   (SQLite group commit: an unknown COMMIT outcome, design 6.2). *)
PublishLostNotCommitted(p) ==
    LET r == att[p].run  rec == att[p].rec IN
    /\ ~Sessions /\ RefReadLocked /\ att[p].st = "ready"
    /\ Verdict(r, rec, att[p].fence) = "Proceed" /\ RegOK(p, r) /\ SlotFree(r, rec)
    /\ att' = [att EXCEPT ![p].st = "retry"]
    /\ UNCHANGED <<durV, held, tview, ghV>>

(* A store with sessions: the writes are done in the session, which now holds
   them and its locks; the reply of COMMIT is lost. *)
PublishToSession(p, i) ==
    LET r == att[p].run  rec == att[p].rec IN
    /\ Sessions /\ RefReadLocked /\ att[p].st = "ready" /\ ~Blocked(r)
    /\ Verdict(r, rec, att[p].fence) = "Proceed" /\ SlotFree(r, rec)
    /\ sess[i].st = "idle" /\ \A q \in Procs : att[q].sid # i
    /\ sess' = [sess EXCEPT ![i] = [st |-> "held", run |-> r, rec |-> rec,
                                    create |-> (refSeq[r] = 0), wf |-> att[p].fence,
                                    term |-> FALSE, dec |-> "none"]]
    /\ att' = [att EXCEPT ![p].st = "unknown", ![p].sid = i]
    /\ UNCHANGED <<segV, held, tview, ghV>>

(* Refused: Stale, Conflict, AlreadyPresent, or the registry moved. *)
PublishRefused(p) ==
    LET r == att[p].run  rec == att[p].rec  v == Verdict(r, rec, att[p].fence) IN
    /\ RefReadLocked /\ att[p].st = "ready" /\ ~Blocked(r)
    /\ (v # "Proceed" \/ ~RegOK(p, r) \/ ~SlotFree(r, rec))
    /\ apBad' = (apBad \/ (v = "AlreadyPresent" /\ HeadRec(r).c.bytes # rec.c.bytes))
    /\ crossRunRefusal' = (crossRunRefusal \/
          (v = "Proceed" /\ ~RegOK(p, r) /\ SlotFree(r, rec)))
    /\ Done(p)
    /\ UNCHANGED <<durV, held, tview, published, decidedPub, wrongDecision,
                   lateAfterAbsent, unknownCollected, takeoverBetween, twoTakers,
                   retryAP, commitAfterUnknown, recheckPublished, recheckAbsent,
                   conflictWhileStored>>

(* --- the validator's read and the write as separate steps ---------------- *)

Validate(p) ==
    LET r == att[p].run  rec == att[p].rec  v == Verdict(r, rec, att[p].fence) IN
    /\ ~RefReadLocked /\ att[p].st = "ready"
    /\ \/ /\ v = "Proceed"
          /\ att' = [att EXCEPT ![p].st = "validated", ![p].vseq = refSeq[r],
                                ![p].vfence = refFence[r], ![p].vhead = refHead[r]]
          /\ UNCHANGED apBad
       \/ /\ v # "Proceed"
          /\ apBad' = (apBad \/ (v = "AlreadyPresent" /\ HeadRec(r).c.bytes # rec.c.bytes))
          /\ Done(p)
    /\ UNCHANGED <<durV, held, tview, published, decidedPub, wrongDecision,
                   lateAfterAbsent, crossRunRefusal, unknownCollected, takeoverBetween,
                   twoTakers, retryAP, commitAfterUnknown, recheckPublished,
                   recheckAbsent, conflictWhileStored>>

(* The write's statement: the CAS predicate against what the validator read. *)
CasHolds(p, r) ==
    /\ (CasPredicate => (refSeq[r] = att[p].vseq /\ refHead[r] = att[p].vhead))
    /\ (CasFence => refFence[r] = att[p].vfence)

WriteAck(p) ==
    LET r == att[p].run  rec == att[p].rec  i == SlotOf(r, rec) IN
    /\ att[p].st = "validated" /\ CasHolds(p, r) /\ SlotFree(r, rec)
    /\ Append(r, i, rec, att[p].fence, FenceAfter(r, rec), 0)
    /\ published' = published \cup {<<r, i, rec>>}
    /\ held' = IF att[p].kind = "create" THEN [held EXCEPT ![p][r] = 1] ELSE held
    /\ Done(p)
    /\ UNCHANGED <<sess, tview, decidedPub, wrongDecision, lateAfterAbsent, apBad,
                   crossRunRefusal, unknownCollected, takeoverBetween, twoTakers,
                   retryAP, commitAfterUnknown, recheckPublished, recheckAbsent,
                   conflictWhileStored>>

WriteRefused(p) ==
    LET r == att[p].run  rec == att[p].rec IN
    /\ att[p].st = "validated" /\ ~(CasHolds(p, r) /\ SlotFree(r, rec))
    /\ Done(p)
    /\ UNCHANGED <<durV, held, tview, ghV>>

(* --- no verdict: the memory store's and SQLite's retry -------------------- *)

(* Re-validate the same request in a new critical section. A stored record
   is answered AlreadyPresent and nothing is written. *)
Retry(p) ==
    LET r == att[p].run  rec == att[p].rec  v == Verdict(r, rec, att[p].fence)
        re == [c |-> rec.c, seq |-> refSeq[r] + 1, prev |-> refHead[r]]
    IN
    /\ ~Sessions /\ att[p].st = "retry"
    /\ \/ /\ RetryAppends /\ StoredIn(r, rec.c) /\ refSeq[r] < MaxSeq
          /\ Append(r, refSeq[r] + 1, re, att[p].fence, refFence[r], 0)
          /\ published' = published \cup {<<r, refSeq[r] + 1, re>>}
          /\ UNCHANGED <<decidedPub, retryAP, wrongDecision>>
       \/ /\ ~(RetryAppends /\ StoredIn(r, rec.c))
          /\ v = "AlreadyPresent"
          /\ published' = published \cup {<<r, rec.seq, rec>>}
          /\ decidedPub' = decidedPub \cup {<<r, rec.seq, rec>>}
          /\ wrongDecision' = (wrongDecision \/ ~Stored(r, rec))
          /\ retryAP' = TRUE
          /\ UNCHANGED segV
       \/ /\ ~(RetryAppends /\ StoredIn(r, rec.c))
          /\ v = "Proceed" /\ SlotFree(r, rec)
          /\ Append(r, SlotOf(r, rec), rec, att[p].fence, FenceAfter(r, rec), 0)
          /\ published' = published \cup {<<r, SlotOf(r, rec), rec>>}
          /\ UNCHANGED <<decidedPub, retryAP, wrongDecision>>
       \/ /\ ~(RetryAppends /\ StoredIn(r, rec.c))
          /\ ~(v = "AlreadyPresent" \/ (v = "Proceed" /\ SlotFree(r, rec)))
          /\ UNCHANGED <<segV, published, decidedPub, retryAP, wrongDecision>>
    /\ Done(p)
    /\ UNCHANGED <<sess, held, tview, lateAfterAbsent, apBad, crossRunRefusal,
                   unknownCollected, takeoverBetween, twoTakers, commitAfterUnknown,
                   recheckPublished, recheckAbsent, conflictWhileStored>>

(* --- the server session ------------------------------------------------- *)

(* COMMIT reaches the server; a signal sent after this does not stop it. *)
ServerCommit(i) ==
    /\ sess[i].st = "held" /\ ~sess[i].term
    /\ sess' = [sess EXCEPT ![i].st = "committing"]
    /\ UNCHANGED <<segV, held, att, tview, ghV>>

(* The COMMIT lands. Its locks kept every other writer of the run away, so
   the record lands at the sequence it was built for. *)
LateCommit(i) ==
    LET r == sess[i].run  rec == sess[i].rec IN
    /\ sess[i].st = "committing"
    /\ IF sess[i].create THEN refSeq[r] = 0
       ELSE refSeq[r] = rec.seq - 1 /\ refHead[r] = rec.prev
    /\ Append(r, rec.seq, rec, sess[i].wf, FenceAfter(r, rec), 0)
    /\ lateAfterAbsent' = (lateAfterAbsent \/ sess[i].dec = "absent")
    /\ commitAfterUnknown' = TRUE
    /\ sess' = [sess EXCEPT ![i] = NoSess]
    /\ UNCHANGED <<held, att, tview, published, decidedPub, wrongDecision, apBad,
                   crossRunRefusal, unknownCollected, takeoverBetween, twoTakers,
                   retryAP, recheckPublished, recheckAbsent, conflictWhileStored>>

(* A session that has not received COMMIT ends and rolls back: after the
   signal, or when the server finds the client gone. *)
SessionAbort(i) ==
    /\ sess[i].st = "held"
    /\ sess' = [sess EXCEPT ![i] = NoSess]
    /\ UNCHANGED <<segV, held, att, tview, ghV>>

(* --- the re-check (postgres_transition_store.cpp:2715-2764) -------------- *)

(* pg_terminate_backend: the signal is sent (:2726-2731). *)
Signal(p) ==
    LET i == att[p].sid IN
    /\ TerminateOnRecheck /\ att[p].st = "unknown" /\ ~att[p].signalled
    /\ sess' = IF i # NoSid /\ Live(i) THEN [sess EXCEPT ![i].term = TRUE] ELSE sess
    /\ att' = [att EXCEPT ![p].signalled = TRUE]
    /\ UNCHANGED <<segV, held, tview, ghV>>

(* The re-read and the decision. With TerminateWaits the termination has
   returned only once the old session ended. The re-read waits on the lock
   it takes. *)
Recheck(p) ==
    LET r == att[p].run  rec == att[p].rec  i == att[p].sid
        stored == Stored(r, rec)
        v == Verdict(r, rec, att[p].fence)
        out == IF ~DecideFromHead THEN "published"
               ELSE IF DecideRule = "segment-at-s"
                    THEN (IF stored THEN "published" ELSE "absent")
               ELSE CASE v = "AlreadyPresent" -> "published"
                      [] v = "Proceed"        -> "absent"
                      [] OTHER                -> "conflict"
    IN
    /\ Sessions /\ att[p].st = "unknown"
    /\ (TerminateOnRecheck => att[p].signalled)
    /\ (TerminateOnRecheck /\ TerminateWaits /\ i # NoSid => ~Live(i))
    /\ RecheckMayRead(r)
    /\ published' = IF out = "published" THEN published \cup {<<r, rec.seq, rec>>} ELSE published
    /\ decidedPub' = IF out = "published" THEN decidedPub \cup {<<r, rec.seq, rec>>} ELSE decidedPub
    /\ wrongDecision' = (wrongDecision \/ (out = "published" /\ ~stored)
                                       \/ (out = "absent" /\ stored))
    /\ sess' = IF i # NoSid /\ Live(i) /\ out = "absent" THEN [sess EXCEPT ![i].dec = "absent"] ELSE sess
    /\ recheckPublished' = (recheckPublished \/ (DecideFromHead /\ out = "published"))
    /\ recheckAbsent' = (recheckAbsent \/ (DecideFromHead /\ out = "absent"))
    /\ conflictWhileStored' = (conflictWhileStored \/ (out = "conflict" /\ stored))
    /\ Done(p)
    /\ UNCHANGED <<segV, held, tview, lateAfterAbsent, apBad, crossRunRefusal,
                   unknownCollected, takeoverBetween, twoTakers, retryAP, commitAfterUnknown>>

(* The defect: after no verdict the writer deletes the segment it tried. *)
DeleteUnknownObject(p) ==
    LET r == att[p].run  rec == att[p].rec IN
    /\ ~KeepUnknownObjects /\ att[p].st = "unknown"
    /\ Stored(r, rec)
    /\ seg' = [seg EXCEPT ![r][rec.seq] = NoRec]
    /\ unknownCollected' = TRUE
    /\ UNCHANGED <<refSeq, refFence, refHead, segFence, segBy, segBump, reg, sess,
                   held, att, tview, published, decidedPub, wrongDecision, lateAfterAbsent,
                   apBad, crossRunRefusal, takeoverBetween, twoTakers, retryAP,
                   commitAfterUnknown, recheckPublished, recheckAbsent, conflictWhileStored>>

-----------------------------------------------------------------------------
(* The takeover: the taker's read, then the store's validated commit        *)
(* (prepare_takeover, transition_validator.h:1116-1147; the next fence is  *)
(* the expected fence + 1).                                                 *)

TakeoverRead(p, r) ==
    /\ ~tview[p].valid /\ refSeq[r] > 0
    /\ tview' = [tview EXCEPT ![p] = [valid |-> TRUE, run |-> r, fence |-> refFence[r],
                                      head |-> refHead[r]]]
    /\ UNCHANGED <<durV, held, att, ghV>>

TakeoverOK(p) ==
    LET r == tview[p].run IN
    /\ tview[p].valid /\ ~Blocked(r)
    /\ refSeq[r] < MaxSeq /\ tview[p].fence < MaxFence
    /\ (TakeoverChecksFence => (refFence[r] = tview[p].fence /\ refHead[r] = tview[p].head))

NextFence(p) == IF TakeoverBumpsFence THEN tview[p].fence + 1 ELSE tview[p].fence

TakeoverCommit(p, ack) ==
    LET r == tview[p].run
        nf == NextFence(p)
        rec == [c |-> TakePub, seq |-> refSeq[r] + 1, prev |-> refHead[r]]
    IN
    /\ TakeoverOK(p)
    /\ Append(r, refSeq[r] + 1, rec, nf, nf, 1)
    \* A lost acknowledgement: the taker does not know it holds the new fence.
    /\ held' = IF ack THEN [held EXCEPT ![p][r] = nf] ELSE held
    /\ takeoverBetween' = (takeoverBetween \/
          \E q \in Procs \ {p} : att[q].run = r /\ att[q].st \in {"ready", "validated"})
    /\ twoTakers' = (twoTakers \/
          \E q \in Procs \ {p} : tview[q].valid /\ tview[q].run = r
                                /\ tview[q].fence = tview[p].fence /\ tview[q].head = tview[p].head)
    /\ tview' = [tview EXCEPT ![p] = NoTView]
    /\ UNCHANGED <<sess, att, published, decidedPub, wrongDecision, lateAfterAbsent,
                   apBad, crossRunRefusal, unknownCollected, retryAP, commitAfterUnknown,
                   recheckPublished, recheckAbsent, conflictWhileStored>>

TakeoverRefused(p) ==
    LET r == tview[p].run IN
    /\ tview[p].valid /\ ~Blocked(r)
    /\ ~(TakeoverChecksFence => (refFence[r] = tview[p].fence /\ refHead[r] = tview[p].head))
    /\ tview' = [tview EXCEPT ![p] = NoTView]
    /\ UNCHANGED <<durV, held, att, ghV>>

(* A crash erases this process's local state only; its server sessions stay. *)
Crash(p) ==
    /\ held' = [held EXCEPT ![p] = [r \in Runs |-> 0]]
    /\ att' = [att EXCEPT ![p] = NoAtt]
    /\ tview' = [tview EXCEPT ![p] = NoTView]
    /\ UNCHANGED <<durV, ghV>>

Next ==
    \/ \E p \in Procs, r \in Runs, c \in Pubs, k \in {"owner", "cancel", "create"} :
          BeginAttempt(p, r, c, k)
    \/ \E p \in Procs, r \in Runs : TakeoverRead(p, r)
    \/ \E p \in Procs, i \in SessIds : PublishToSession(p, i)
    \/ \E p \in Procs, ack \in BOOLEAN : TakeoverCommit(p, ack)
    \/ \E p \in Procs :
          \/ ReadRef(p) \/ PublishAck(p) \/ PublishLost(p) \/ PublishLostNotCommitted(p)
          \/ PublishRefused(p) \/ Validate(p) \/ WriteAck(p) \/ WriteRefused(p)
          \/ Retry(p) \/ Signal(p) \/ Recheck(p) \/ DeleteUnknownObject(p)
          \/ TakeoverRefused(p) \/ Crash(p)
    \/ \E i \in SessIds : ServerCommit(i) \/ LateCommit(i) \/ SessionAbort(i)

Spec == Init /\ [][Next]_vars

-----------------------------------------------------------------------------
(* TypeOK.                                                                  *)

TypeOK ==
    /\ refSeq \in [Runs -> 0..MaxSeq]
    /\ refFence \in [Runs -> 0..MaxFence]
    /\ refHead \in [Runs -> JidVals \cup {NoJid}]
    /\ seg \in [Runs -> [1..MaxSeq -> Recs \cup {NoRec}]]
    /\ segFence \in [Runs -> [1..MaxSeq -> 0..MaxFence]]
    /\ segBy \in [Runs -> [1..MaxSeq -> 0..MaxFence]]
    /\ segBump \in [Runs -> [1..MaxSeq -> {0, 1}]]
    /\ reg \in (Runs \X (1..MaxSeq)) \cup {NoJid}
    /\ sess \in [SessIds -> [st : {"idle", "held", "committing"}, run : Runs \cup {NoRun},
                             rec : Recs \cup {NoRec}, create : BOOLEAN, wf : 0..MaxFence,
                             term : BOOLEAN, dec : {"none", "absent"}]]
    /\ held \in [Procs -> [Runs -> 0..MaxFence]]
    /\ att \in [Procs -> [st : AttStates, run : Runs \cup {NoRun}, c : Pubs \cup {NoPub},
                          kind : Kinds, fence : 0..MaxFence, rec : Recs \cup {NoRec},
                          sid : SessIds \cup {NoSid}, signalled : BOOLEAN,
                          vreg : (Runs \X (1..MaxSeq)) \cup {NoJid},
                          vseq : 0..MaxSeq, vfence : 0..MaxFence,
                          vhead : JidVals \cup {NoJid}]]
    /\ tview \in [Procs -> [valid : BOOLEAN, run : Runs \cup {NoRun}, fence : 0..MaxFence,
                            head : JidVals \cup {NoJid}]]
    /\ published \subseteq (Runs \X (1..MaxSeq) \X Recs)
    /\ decidedPub \subseteq (Runs \X (1..MaxSeq) \X Recs)
    /\ wrongDecision \in BOOLEAN /\ lateAfterAbsent \in BOOLEAN /\ apBad \in BOOLEAN
    /\ crossRunRefusal \in BOOLEAN /\ unknownCollected \in BOOLEAN
    /\ takeoverBetween \in BOOLEAN /\ twoTakers \in BOOLEAN /\ retryAP \in BOOLEAN
    /\ commitAfterUnknown \in BOOLEAN /\ recheckPublished \in BOOLEAN
    /\ recheckAbsent \in BOOLEAN /\ conflictWhileStored \in BOOLEAN

-----------------------------------------------------------------------------
(* The invariants the design names (design input, section 3).               *)

(* Every record answered Published is, and stays, at the sequence it was
   committed at; a stream is exactly sequences 1..n of its ref, each record
   at its own sequence and naming the record before it (the journal's hash
   chain); the ref's head id is the id of segment n. *)
NoLostUpdate ==
    /\ \A x \in published : x[2] <= refSeq[x[1]] /\ seg[x[1]][x[2]] = x[3]
    /\ \A r \in Runs :
         /\ \A i \in 1..refSeq[r] :
               /\ seg[r][i].seq = i
               /\ seg[r][i].prev = (IF i = 1 THEN NoJid ELSE JidOf(seg[r][i - 1]))
         /\ \A i \in (refSeq[r] + 1)..MaxSeq : seg[r][i] = NoRec
         /\ (refSeq[r] > 0 => refHead[r] = JidOf(seg[r][refSeq[r]]))

(* The fence after segment i is 1 plus the takeover segments up to i: the
   fence never decreases and a takeover raises it by exactly 1. *)
FenceMonotone ==
    \A r \in Runs :
        /\ refSeq[r] > 0 =>
              refFence[r] = 1 + Cardinality({i \in 1..refSeq[r] : segBump[r][i] = 1})
        /\ \A i \in 1..refSeq[r] :
              segFence[r][i] = 1 + Cardinality({j \in 1..i : segBump[r][j] = 1})

(* No segment is committed, and no ref moved, by a writer whose fence is not
   the ref's fence at that moment. *)
NoStaleWrite ==
    \A r \in Runs : \A i \in 1..refSeq[r] : segBy[r][i] = segFence[r][i]

AlreadyPresentSameBytes == ~apBad

(* No publication content is stored at two sequences of one stream. *)
RetryRewritesNoObject ==
    \A r \in Runs : \A i, j \in 1..refSeq[r] :
        (i # j /\ seg[r][i].c # TakePub) => seg[r][i].c # seg[r][j].c

(* An update is refused only on a row of its own read or move set. *)
CreateRunIndependent == ~crossRunRefusal

(* A re-check's deciding answer equals what was stored when it decided, a
   "published" answer stays true, and a session whose writer decided "did not
   land" never lands afterwards. Answers are durable ghosts: neither a crash
   nor a new attempt clears them. *)
HeadIdDecidesOutcome ==
    /\ ~wrongDecision
    /\ ~lateAfterAbsent
    /\ \A x \in decidedPub : x[2] <= refSeq[x[1]] /\ seg[x[1]][x[2]] = x[3]

UnknownNeverCollected == ~unknownCollected

-----------------------------------------------------------------------------
(* Reachability probes, expected to be violated.                            *)

P_TakeoverBetweenReadAndWrite == ~takeoverBetween
P_TwoWritersDifferentFences ==
    ~\E p, q \in Procs, r \in Runs :
        p # q /\ held[p][r] > 0 /\ held[q][r] > 0 /\ held[p][r] # held[q][r]
P_RetryAlreadyPresent == ~retryAP
P_CommitAfterNoVerdict == ~commitAfterUnknown
P_RecheckPublished == ~recheckPublished
P_RecheckAbsent == ~recheckAbsent
P_TwoTakersInFlight == ~twoTakers
P_RecheckConflictWhileStored == ~conflictWhileStored
(* A server session is still live after its writer's process crashed. *)
P_SessionOutlivesWriter ==
    ~\E i \in SessIds : Live(i) /\ \A p \in Procs : att[p].sid # i
=============================================================================
