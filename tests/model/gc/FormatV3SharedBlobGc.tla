----------------------- MODULE FormatV3SharedBlobGc -----------------------
(***************************************************************************)
(* TLA+ model of Record Format v3 shared_blob + segment_blob_edge          *)
(* lifecycle under PostgreSQL concurrent writer/GC interleavings (unlocked *)
(* PostgresStage / cross-connection writers with RI_FKey_check_ins latest  *)
(* visibility vs GC Tx3). SQLite serialized BEGIN IMMEDIATE and store-locked*)
(* REPEATABLE READ publications are strict subsets of these interleavings. *)
(*                                                                         *)
(* Models:                                                                 *)
(* - Content-addressed shared_blob(digest) & segment_blob_edge(seg,digest) *)
(* - Writer pipeline: ON CONFLICT DO NOTHING -> seg -> edge (immediate FK  *)
(*   with FOR KEY SHARE pin; 23503 -> RetryableConflict) -> commit / abort *)
(* - GC Phase 3 sweep: dead edges -> dead segments -> candidate unref      *)
(*   blobs via per-candidate SAVEPOINT + NOT EXISTS recheck                *)
(* - Liveness / reachability probes and protocol fault mutants              *)
(***************************************************************************)
EXTENDS Integers, FiniteSets

CONSTANTS
    Blobs,
    Segs,
    Writers,
    GCs,
    MaxGcEpoch,
    Mutant

VARIABLES
    committedBlobs,
    committedSegs,
    committedEdges,
    liveSegs,
    gcEpoch,
    writer,
    gc,
    cleanCollected,
    rerefRetrySucceeded,
    pgSavepointSkippedLive

vars == <<
    committedBlobs,
    committedSegs,
    committedEdges,
    liveSegs,
    gcEpoch,
    writer,
    gc,
    cleanCollected,
    rerefRetrySucceeded,
    pgSavepointSkippedLive
>>

Null == "none"

ValidMutants == {
    "none",
    "NoBlobFkConcurrentReref",
    "GcDeleteNoRecheck",
    "InsertEdgeBeforeBlob",
    "DeleteBlobWhileSegmentLive",
    "NoSavepointOnGcFkConflict"
}

ASSUME Mutant \in ValidMutants

WriterStates == {
    "idle",
    "ins_blob",
    "ins_seg",
    "ins_edge",
    "commit_ready",
    "retry_conflict"
}

GcStates == {
    "idle",
    "marked",
    "sweeping_edges",
    "sweeping_segs",
    "sweeping_blobs"
}

DefaultWriter == [
    pc           |-> "idle",
    seg          |-> Null,
    blob         |-> Null,
    insertedBlob |-> FALSE,
    edgeInserted |-> FALSE,
    pinnedBlob   |-> FALSE,
    needsRetry   |-> FALSE
]

DefaultGc == [
    pc               |-> "idle",
    epoch            |-> 0,
    victims          |-> {},
    pendingDelEdges  |-> {},
    pendingDelSegs   |-> {},
    candidates       |-> {},
    pendingDelBlobs  |-> {},
    waitingFkBlob    |-> Null,
    savepointSkipped |-> {},
    txAborted25P02   |-> FALSE
]

-----------------------------------------------------------------------------
(* Helper predicates                                                       *)
-----------------------------------------------------------------------------

WriterOwnsSeg(w, s) ==
    writer[w].pc # "idle" /\ writer[w].seg = s

AnyGcPendingDelEdge(s, b) ==
    \E g \in GCs : <<s, b>> \in gc[g].pendingDelEdges

AnyGcPendingDelSeg(s) ==
    \E g \in GCs : s \in gc[g].pendingDelSegs

AnyGcPendingDelBlob(b) ==
    \E g \in GCs : b \in gc[g].pendingDelBlobs

AnyWriterPinnedBlob(b) ==
    \E w \in Writers : writer[w].pinnedBlob /\ writer[w].blob = b

AnyWriterInsertingBlob(b) ==
    \E w \in Writers : writer[w].insertedBlob /\ writer[w].blob = b

SegReferencedByLiveRoot(s) == s \in liveSegs

BlobHasCommittedEdgeExcluding(b, exclEdges) ==
    \E e \in (committedEdges \ exclEdges) : e[2] = b

-----------------------------------------------------------------------------
(* Initial state                                                           *)
-----------------------------------------------------------------------------

Init ==
    /\ committedBlobs = {}
    /\ committedSegs = {}
    /\ committedEdges = {}
    /\ liveSegs = {}
    /\ gcEpoch = 0
    /\ writer = [w \in Writers |-> DefaultWriter]
    /\ gc = [g \in GCs |-> DefaultGc]
    /\ cleanCollected = FALSE
    /\ rerefRetrySucceeded = FALSE
    /\ pgSavepointSkippedLive = FALSE

-----------------------------------------------------------------------------
(* Root liveness transitions                                               *)
-----------------------------------------------------------------------------

(* A committed live segment completes its retention window and becomes unreferenced. *)
UnrefSeg(s) ==
    /\ s \in liveSegs
    /\ liveSegs' = liveSegs \ {s}
    /\ UNCHANGED <<committedBlobs, committedSegs, committedEdges, gcEpoch,
                   writer, gc, cleanCollected, rerefRetrySucceeded, pgSavepointSkippedLive>>

-----------------------------------------------------------------------------
(* Writer actions                                                          *)
-----------------------------------------------------------------------------

(* Normal writer starts by planning segment s referencing blob b, OR retries after 23503. *)
WriterStart(w, s, b) ==
    /\ \/ writer[w].pc = "idle"
       \/ writer[w].pc = "retry_conflict"
    /\ s \notin committedSegs
    /\ \A w2 \in Writers : ~WriterOwnsSeg(w2, s)
    /\ \/ Mutant # "InsertEdgeBeforeBlob"
       \/ b \notin committedBlobs
    /\ LET nextPc == IF Mutant = "InsertEdgeBeforeBlob" THEN "ins_seg" ELSE "ins_blob"
           keepRetryFlag == (writer[w].pc = "retry_conflict")
       IN
        /\ writer' = [writer EXCEPT ![w] = [
               pc           |-> nextPc,
               seg          |-> s,
               blob         |-> b,
               insertedBlob |-> FALSE,
               edgeInserted |-> FALSE,
               pinnedBlob   |-> FALSE,
               needsRetry   |-> keepRetryFlag
           ]]
        /\ UNCHANGED <<committedBlobs, committedSegs, committedEdges, liveSegs,
                       gcEpoch, gc, cleanCollected, rerefRetrySucceeded, pgSavepointSkippedLive>>

(* Step 1: INSERT INTO shared_blob (...) ON CONFLICT (owner_ordinal, digest) DO NOTHING *)
WriterInsertBlob(w) ==
    /\ writer[w].pc = "ins_blob"
    /\ LET b == writer[w].blob IN
        (* Under READ COMMITTED, if a GC currently holds an uncommitted DELETE on b,
           INSERT ... ON CONFLICT DO NOTHING blocks waiting for GC's transaction/savepoint. *)
        /\ ~AnyGcPendingDelBlob(b)
        (* Serialize concurrent fresh tuple insertion of the same blob across uncommitted writers. *)
        /\ (b \in committedBlobs \/ ~AnyWriterInsertingBlob(b))
        /\ LET freshInsert == (b \notin committedBlobs)
           IN
            /\ writer' = [writer EXCEPT ![w].pc = "ins_seg",
                                      ![w].insertedBlob = freshInsert]
            /\ UNCHANGED <<committedBlobs, committedSegs, committedEdges, liveSegs,
                           gcEpoch, gc, cleanCollected, rerefRetrySucceeded, pgSavepointSkippedLive>>

(* Step 2: INSERT INTO *_segment *)
WriterInsertSeg(w) ==
    /\ writer[w].pc = "ins_seg"
    /\ writer' = [writer EXCEPT ![w].pc = "ins_edge"]
    /\ UNCHANGED <<committedBlobs, committedSegs, committedEdges, liveSegs,
                   gcEpoch, gc, cleanCollected, rerefRetrySucceeded, pgSavepointSkippedLive>>

(* Step 3: INSERT INTO segment_blob_edge (immediate non-deferrable FK on shared_blob) *)
WriterInsertEdge(w) ==
    /\ writer[w].pc = "ins_edge"
    /\ LET s == writer[w].seg
           b == writer[w].blob
       IN
        IF Mutant = "InsertEdgeBeforeBlob" THEN
            (* Buggy mutant writes edge BEFORE shared_blob was inserted, skipping FK enforcement. *)
            /\ writer' = [writer EXCEPT ![w].pc = "commit_ready",
                                      ![w].edgeInserted = TRUE]
            /\ UNCHANGED <<committedBlobs, committedSegs, committedEdges, liveSegs,
                           gcEpoch, gc, cleanCollected, rerefRetrySucceeded, pgSavepointSkippedLive>>
        ELSE IF AnyGcPendingDelBlob(b) THEN
            (* In PG READ COMMITTED, RI_FKey_check_ins blocks waiting on GC's DELETE lock until GC commits. *)
            FALSE
        ELSE IF (b \in committedBlobs \/ writer[w].insertedBlob) THEN
            (* Blob row present: RI_FKey_check_ins acquires FOR KEY SHARE pin on shared_blob(b). *)
            /\ writer' = [writer EXCEPT ![w].pc = "commit_ready",
                                      ![w].edgeInserted = TRUE,
                                      ![w].pinnedBlob = TRUE]
            /\ UNCHANGED <<committedBlobs, committedSegs, committedEdges, liveSegs,
                           gcEpoch, gc, cleanCollected, rerefRetrySucceeded, pgSavepointSkippedLive>>
        ELSE IF Mutant = "NoBlobFkConcurrentReref" THEN
            (* Buggy mutant lacks FK: edge insert succeeds even though GC concurrently deleted b! *)
            /\ writer' = [writer EXCEPT ![w].pc = "commit_ready",
                                      ![w].edgeInserted = TRUE,
                                      ![w].pinnedBlob = FALSE]
            /\ UNCHANGED <<committedBlobs, committedSegs, committedEdges, liveSegs,
                           gcEpoch, gc, cleanCollected, rerefRetrySucceeded, pgSavepointSkippedLive>>
        ELSE
            (* Normal immediate FK raises SQLSTATE 23503 naming kSegmentBlobEdgeBlobFkConstraintName -> RetryableConflict. *)
            /\ writer' = [writer EXCEPT ![w] = [
                   DefaultWriter EXCEPT
                       !.pc = "retry_conflict",
                       !.needsRetry = TRUE
               ]]
            /\ UNCHANGED <<committedBlobs, committedSegs, committedEdges, liveSegs,
                           gcEpoch, gc, cleanCollected, rerefRetrySucceeded, pgSavepointSkippedLive>>

(* Step 4: Writer commits segment, any new blob, edge, and marks seg live in root refs. *)
WriterCommit(w) ==
    /\ writer[w].pc = "commit_ready"
    /\ LET s == writer[w].seg
           b == writer[w].blob
           wasRetry == writer[w].needsRetry
       IN
        /\ committedBlobs' = IF writer[w].insertedBlob THEN committedBlobs \cup {b} ELSE committedBlobs
        /\ committedSegs' = committedSegs \cup {s}
        /\ committedEdges' = committedEdges \cup {<<s, b>>}
        /\ liveSegs' = liveSegs \cup {s}
        /\ writer' = [writer EXCEPT ![w] = DefaultWriter]
        /\ rerefRetrySucceeded' = (rerefRetrySucceeded \/ wasRetry)
        /\ UNCHANGED <<gcEpoch, gc, cleanCollected, pgSavepointSkippedLive>>

(* Spontaneous abort/timeout/retry reset of an uncommitted writer. *)
WriterAbort(w) ==
    /\ writer[w].pc \notin {"idle"}
    /\ writer' = [writer EXCEPT ![w] = DefaultWriter]
    /\ UNCHANGED <<committedBlobs, committedSegs, committedEdges, liveSegs,
                   gcEpoch, gc, cleanCollected, rerefRetrySucceeded, pgSavepointSkippedLive>>

-----------------------------------------------------------------------------
(* GC actions (Phase 3 sweep under READ COMMITTED with SAVEPOINT)          *)
-----------------------------------------------------------------------------

(* GC finishes mark phase: computes victim segments = currently committed non-live segments. *)
GcMark(g) ==
    /\ gc[g].pc = "idle"
    /\ gcEpoch < MaxGcEpoch
    /\ \A g2 \in GCs : gc[g2].pc = "idle"
    /\ LET victimSet == {s \in committedSegs : ~SegReferencedByLiveRoot(s)}
           edgeSet == {e \in committedEdges : e[1] \in victimSet}
       IN
        /\ (victimSet # {} \/ committedBlobs # {})
        /\ gcEpoch' = gcEpoch + 1
        /\ gc' = [gc EXCEPT ![g] = [
               DefaultGc EXCEPT
                   !.pc = "sweeping_edges",
                   !.epoch = gcEpoch + 1,
                   !.victims = victimSet,
                   !.pendingDelEdges = edgeSet
           ]]
        /\ UNCHANGED <<committedBlobs, committedSegs, committedEdges, liveSegs,
                       writer, cleanCollected, rerefRetrySucceeded, pgSavepointSkippedLive>>

(* Step 3a of GC Phase 3: delete segment_blob_edge rows belonging to victim segments. *)
GcSweepEdges(g) ==
    /\ gc[g].pc = "sweeping_edges"
    /\ IF Mutant = "DeleteBlobWhileSegmentLive" THEN
           (* Mutant bypasses dead edge & segment cleanup first, jumping straight to blob sweep! *)
           /\ gc' = [gc EXCEPT ![g].pc = "sweeping_blobs",
                               ![g].candidates = committedBlobs,
                               ![g].pendingDelEdges = {}]
           /\ UNCHANGED <<committedBlobs, committedSegs, committedEdges, liveSegs,
                          gcEpoch, writer, cleanCollected, rerefRetrySucceeded, pgSavepointSkippedLive>>
       ELSE
           /\ gc' = [gc EXCEPT ![g].pc = "sweeping_segs",
                               ![g].pendingDelSegs = gc[g].victims]
           /\ UNCHANGED <<committedBlobs, committedSegs, committedEdges, liveSegs,
                          gcEpoch, writer, cleanCollected, rerefRetrySucceeded, pgSavepointSkippedLive>>

(* Step 3b of GC Phase 3: delete victim segments (assuming no live refs; edge already cleared). *)
GcSweepSegs(g) ==
    /\ gc[g].pc = "sweeping_segs"
    /\ LET safeVictims == {s \in gc[g].victims : s \notin liveSegs}
       IN
        /\ safeVictims = gc[g].victims
        (* Query candidate unreferenced shared_blob rows under READ COMMITTED AFTER deleting victim edges. *)
        /\ LET cands == {
                   b \in committedBlobs :
                       ~BlobHasCommittedEdgeExcluding(b, gc[g].pendingDelEdges)
               }
           IN
            /\ gc' = [gc EXCEPT ![g].pc = "sweeping_blobs",
                                ![g].candidates = cands]
            /\ UNCHANGED <<committedBlobs, committedSegs, committedEdges, liveSegs,
                           gcEpoch, writer, cleanCollected, rerefRetrySucceeded, pgSavepointSkippedLive>>

(* Step 3c-1: Start candidate DELETE under SAVEPOINT for blob b \in candidates. *)
GcTryDeleteBlob(g, b) ==
    /\ gc[g].pc = "sweeping_blobs"
    /\ gc[g].waitingFkBlob = Null
    /\ b \in gc[g].candidates
    /\ IF Mutant = "GcDeleteNoRecheck" THEN
           (* Mutant omits NOT EXISTS recheck and deletes unconditionally ignoring committed edges. *)
           /\ gc' = [gc EXCEPT ![g].candidates = gc[g].candidates \ {b},
                               ![g].pendingDelBlobs = gc[g].pendingDelBlobs \cup {b}]
           /\ UNCHANGED <<committedBlobs, committedSegs, committedEdges, liveSegs,
                          gcEpoch, writer, cleanCollected, rerefRetrySucceeded, pgSavepointSkippedLive>>
       ELSE IF Mutant = "DeleteBlobWhileSegmentLive" THEN
           (* Mutant forces deletion even while committed segments still reference b! *)
           /\ gc' = [gc EXCEPT ![g].candidates = gc[g].candidates \ {b},
                               ![g].pendingDelBlobs = gc[g].pendingDelBlobs \cup {b}]
           /\ UNCHANGED <<committedBlobs, committedSegs, committedEdges, liveSegs,
                          gcEpoch, writer, cleanCollected, rerefRetrySucceeded, pgSavepointSkippedLive>>
       ELSE
           (* Execute DELETE FROM shared_blob WHERE digest = b AND NOT EXISTS (committed edge excluding pendingDelEdges). *)
           IF BlobHasCommittedEdgeExcluding(b, gc[g].pendingDelEdges) THEN
               (* Concurrent writer already committed a new edge to b; NOT EXISTS skips b cleanly. *)
               /\ gc' = [gc EXCEPT ![g].candidates = gc[g].candidates \ {b}]
               /\ UNCHANGED <<committedBlobs, committedSegs, committedEdges, liveSegs,
                              gcEpoch, writer, cleanCollected, rerefRetrySucceeded, pgSavepointSkippedLive>>
           ELSE IF AnyWriterPinnedBlob(b) THEN
               (* Writer holds uncommitted FOR KEY SHARE on b! PG DELETE blocks inside candidate SAVEPOINT. *)
               /\ gc' = [gc EXCEPT ![g].waitingFkBlob = b]
               /\ UNCHANGED <<committedBlobs, committedSegs, committedEdges, liveSegs,
                              gcEpoch, writer, cleanCollected, rerefRetrySucceeded, pgSavepointSkippedLive>>
           ELSE
               (* No committed edge and no active FOR KEY SHARE pin: acquire uncommitted delete lock on b. *)
               /\ gc' = [gc EXCEPT ![g].candidates = gc[g].candidates \ {b},
                                   ![g].pendingDelBlobs = gc[g].pendingDelBlobs \cup {b}]
               /\ UNCHANGED <<committedBlobs, committedSegs, committedEdges, liveSegs,
                              gcEpoch, writer, cleanCollected, rerefRetrySucceeded, pgSavepointSkippedLive>>

(* Step 3c-2: Writer resolved while GC was waiting on FOR KEY SHARE pin for waitingFkBlob. *)
GcResolveFkWait(g) ==
    /\ gc[g].pc = "sweeping_blobs"
    /\ gc[g].waitingFkBlob # Null
    /\ LET b == gc[g].waitingFkBlob IN
        /\ ~AnyWriterPinnedBlob(b)
        /\ IF BlobHasCommittedEdgeExcluding(b, gc[g].pendingDelEdges) THEN
               (* Writer committed <<s, b>> while GC awaited lock -> immediate FK triggers 23503! *)
               IF Mutant = "NoSavepointOnGcFkConflict" THEN
                   (* Buggy mutant has no SAVEPOINT: Tx3 enters aborted 25P02 state! *)
                   /\ gc' = [gc EXCEPT ![g].waitingFkBlob = Null,
                                       ![g].candidates = gc[g].candidates \ {b},
                                       ![g].txAborted25P02 = TRUE]
                   /\ UNCHANGED <<committedBlobs, committedSegs, committedEdges, liveSegs,
                                  gcEpoch, writer, cleanCollected, rerefRetrySucceeded, pgSavepointSkippedLive>>
               ELSE
                   (* Normal SAVEPOINT rolls back only this candidate delete, marks skipped, preserves Tx3! *)
                   /\ gc' = [gc EXCEPT ![g].waitingFkBlob = Null,
                                       ![g].candidates = gc[g].candidates \ {b},
                                       ![g].savepointSkipped = gc[g].savepointSkipped \cup {b}]
                   /\ UNCHANGED <<committedBlobs, committedSegs, committedEdges, liveSegs,
                                  gcEpoch, writer, cleanCollected, rerefRetrySucceeded, pgSavepointSkippedLive>>
           ELSE
               (* Writer aborted without committing: GC proceeds to delete b cleanly! *)
               /\ gc' = [gc EXCEPT ![g].waitingFkBlob = Null,
                                   ![g].candidates = gc[g].candidates \ {b},
                                   ![g].pendingDelBlobs = gc[g].pendingDelBlobs \cup {b}]
               /\ UNCHANGED <<committedBlobs, committedSegs, committedEdges, liveSegs,
                              gcEpoch, writer, cleanCollected, rerefRetrySucceeded, pgSavepointSkippedLive>>

(* Step 3d: Commit GC Phase 3 transaction when all candidate blobs have been processed. *)
GcCommit(g) ==
    /\ gc[g].pc = "sweeping_blobs"
    /\ gc[g].waitingFkBlob = Null
    /\ gc[g].candidates = {}
    /\ ~gc[g].txAborted25P02
    /\ LET hadClean == (gc[g].pendingDelSegs # {} /\ gc[g].pendingDelBlobs # {})
           hadSkipAndDel == (gc[g].savepointSkipped # {} /\ gc[g].pendingDelBlobs # {})
       IN
        /\ committedEdges' = committedEdges \ gc[g].pendingDelEdges
        /\ committedSegs' = committedSegs \ gc[g].pendingDelSegs
        /\ committedBlobs' = committedBlobs \ gc[g].pendingDelBlobs
        /\ cleanCollected' = (cleanCollected \/ hadClean)
        /\ pgSavepointSkippedLive' = (pgSavepointSkippedLive \/ hadSkipAndDel)
        /\ gc' = [gc EXCEPT ![g] = DefaultGc]
        /\ UNCHANGED <<liveSegs, gcEpoch, writer, rerefRetrySucceeded>>

(* GC rollback (conflict, serialization failure, or cleanup of aborted 25P02 Tx3). *)
GcAbort(g) ==
    /\ gc[g].pc # "idle"
    /\ gc' = [gc EXCEPT ![g] = DefaultGc]
    /\ UNCHANGED <<committedBlobs, committedSegs, committedEdges, liveSegs,
                   gcEpoch, writer, cleanCollected, rerefRetrySucceeded, pgSavepointSkippedLive>>

-----------------------------------------------------------------------------
(* Next-state relation                                                     *)
-----------------------------------------------------------------------------

Next ==
    \/ \E s \in Segs : UnrefSeg(s)
    \/ \E w \in Writers, s \in Segs, b \in Blobs : WriterStart(w, s, b)
    \/ \E w \in Writers : WriterInsertBlob(w)
    \/ \E w \in Writers : WriterInsertSeg(w)
    \/ \E w \in Writers : WriterInsertEdge(w)
    \/ \E w \in Writers : WriterCommit(w)
    \/ \E w \in Writers : WriterAbort(w)
    \/ \E g \in GCs : GcMark(g)
    \/ \E g \in GCs : GcSweepEdges(g)
    \/ \E g \in GCs : GcSweepSegs(g)
    \/ \E g \in GCs, b \in Blobs : GcTryDeleteBlob(g, b)
    \/ \E g \in GCs : GcResolveFkWait(g)
    \/ \E g \in GCs : GcCommit(g)
    \/ \E g \in GCs : GcAbort(g)

Spec == Init /\ [][Next]_vars

-----------------------------------------------------------------------------
(* Safety invariants                                                       *)
-----------------------------------------------------------------------------

TypeOK ==
    /\ committedBlobs \subseteq Blobs
    /\ committedSegs \subseteq Segs
    /\ committedEdges \subseteq (Segs \X Blobs)
    /\ liveSegs \subseteq committedSegs
    /\ gcEpoch \in 0..MaxGcEpoch
    /\ cleanCollected \in BOOLEAN
    /\ rerefRetrySucceeded \in BOOLEAN
    /\ pgSavepointSkippedLive \in BOOLEAN
    /\ \A w \in Writers :
        /\ writer[w].pc \in WriterStates
        /\ writer[w].seg \in (Segs \cup {Null})
        /\ writer[w].blob \in (Blobs \cup {Null})
        /\ writer[w].insertedBlob \in BOOLEAN
        /\ writer[w].edgeInserted \in BOOLEAN
        /\ writer[w].pinnedBlob \in BOOLEAN
        /\ writer[w].needsRetry \in BOOLEAN
    /\ \A g \in GCs :
        /\ gc[g].pc \in GcStates
        /\ gc[g].epoch \in 0..MaxGcEpoch
        /\ gc[g].victims \subseteq Segs
        /\ gc[g].pendingDelEdges \subseteq (Segs \X Blobs)
        /\ gc[g].pendingDelSegs \subseteq Segs
        /\ gc[g].candidates \subseteq Blobs
        /\ gc[g].pendingDelBlobs \subseteq Blobs
        /\ gc[g].waitingFkBlob \in (Blobs \cup {Null})
        /\ gc[g].savepointSkipped \subseteq Blobs
        /\ gc[g].txAborted25P02 \in BOOLEAN

NoDanglingBlobRef ==
    \A e \in committedEdges : e[2] \in committedBlobs

EdgeTargetAlwaysExists ==
    /\ \A w \in Writers :
        writer[w].edgeInserted => (writer[w].blob \in committedBlobs \/ writer[w].insertedBlob)
    /\ NoDanglingBlobRef

GcRespectsCommittedEdges ==
    \A g \in GCs :
        \A b \in gc[g].pendingDelBlobs :
            ~BlobHasCommittedEdgeExcluding(b, gc[g].pendingDelEdges)

NoUnrecoveredGcTxAbort ==
    \A g \in GCs : ~gc[g].txAborted25P02

BlobEdgeMatchesLiveSeg ==
    \A e \in committedEdges : e[1] \in committedSegs

-----------------------------------------------------------------------------
(* Liveness / reachability probes (expected exit code 12 when checked)     *)
-----------------------------------------------------------------------------

P_NoCleanCollect == ~cleanCollected
P_NoRerefRetrySucceeds == ~rerefRetrySucceeded
P_NoPgSavepointSkipsLive == ~pgSavepointSkippedLive

=============================================================================
