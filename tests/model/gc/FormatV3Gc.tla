----------------------------- MODULE FormatV3Gc -----------------------------
(***************************************************************************************)
(* Record-format v3 GC protocol: reachability via edges and whole-frame closure,       *)
(* immediate foreign-key / live re-check locking, durable GC epoch fencing,            *)
(* write quarantine, live v2 writer exclusion, generation-index protection of initial  *)
(* segment/frame/peer, cross-transaction references, Collected and RetryableConflict.  *)
(***************************************************************************************)
EXTENDS Naturals, FiniteSets, TLC

CONSTANTS
  GCs,        (* set of GC workers, e.g. {"g1", "g2"} *)
  MaxGcEpoch, (* bound on durable GC leadership fence bumps *)
  Mutant      (* "none", "FrameDeletedInPart", "NoFkConcurrentReref",
                 "NoDeleteRecheck", "GcWithLiveV2Writer", "StaleGcDeletes",
                 "MissingGenIndexEdge", "MissingCrossTxEdge",
                 "DeleteWithoutQuarantine", "WriterIgnoresCollected" *)

(* Fixed 4-segment scenario covering multi-segment frame, peer, gen-index, cross-tx:
   1: stream runA, frame 1 prefix (generation initial run segment)
   2: stream runA, frame 1 continuation (frameStart=1, depends on peer 3)
   3: stream linA, lineage segment peer of segment 2
   4: stream runB, cross-transaction segment referencing target segment 1 *)
SegIds == {1, 2, 3, 4}

FrameOf(s) == IF s \in {1, 2} THEN {1, 2} ELSE {s}

AllEdges == SegIds \X SegIds

VARIABLES
  durSegs,                 (* durable stored segments *)
  createdSegs,             (* segments created so far *)
  runRefA,                 (* 0 (retired) or 2 *)
  runRefB,                 (* 0 (uncreated) or 4 *)
  genIndexActive,          (* TRUE while generation index row points to segment 1 *)
  crossTxRefActive,        (* TRUE once committed runB logically references target 1 *)
  edges,                   (* durable directed edges <<src, dst>> *)
  quarantine,              (* uncommitted segment ids held by live write quarantine *)
  fkLocks,                 (* target ids held by active writer FK / live-tx guards *)
  liveV2Writer,            (* TRUE when an older/v2 writer is active in this scope *)
  v2LiveRef,               (* 0 (inactive) or 1 (un-edged v2 writer reference to seg 1) *)
  gcEpoch,                 (* durable GC epoch fence *)
  gcState,                 (* per-GC local state *)
  writer,                  (* cross-tx writer targeting segment 1 *)
  everDeletedSegment,      (* observability: at least one GC sweep deleted segments *)
  everCollectedVerdict,    (* observability: writer received Collected verdict *)
  everCommitCollected,     (* observability: staged writer hit Collected before commit *)
  everRetryableConflict,   (* observability: GC hit RetryableConflict *)
  everMarkToSweepConflict, (* observability: post-mark commit caused sweep conflict *)
  staleGcDeleted,          (* safety tracker: a stale-epoch GC deleted segments *)
  gcDeletedWithV2          (* safety tracker: GC deleted while liveV2Writer = TRUE *)

vars == <<durSegs, createdSegs, runRefA, runRefB, genIndexActive, crossTxRefActive,
          edges, quarantine, fkLocks, liveV2Writer, v2LiveRef, gcEpoch, gcState, writer,
          everDeletedSegment, everCollectedVerdict, everCommitCollected,
          everRetryableConflict, everMarkToSweepConflict,
          staleGcDeleted, gcDeletedWithV2>>

IdleGc == [phase |-> "idle", epoch |-> 0, snapUnreach |-> {}]

Init ==
  /\ durSegs = {1, 2, 3}
  /\ createdSegs = {1, 2, 3}
  /\ runRefA = 2
  /\ runRefB = 0
  /\ genIndexActive = TRUE
  /\ crossTxRefActive = FALSE
  /\ edges = {<<2, 1>>, <<2, 3>>}
  /\ quarantine = {}
  /\ fkLocks = {}
  /\ liveV2Writer = FALSE
  /\ v2LiveRef = 0
  /\ gcEpoch = 0
  /\ gcState = [g \in GCs |-> IdleGc]
  /\ writer = [phase |-> "idle", target |-> 0, locked |-> FALSE]
  /\ everDeletedSegment = FALSE
  /\ everCollectedVerdict = FALSE
  /\ everCommitCollected = FALSE
  /\ everRetryableConflict = FALSE
  /\ everMarkToSweepConflict = FALSE
  /\ staleGcDeleted = FALSE
  /\ gcDeletedWithV2 = FALSE

MarkRoots ==
  (IF runRefA # 0 THEN {runRefA} ELSE {})
    \cup (IF runRefB # 0 THEN {runRefB} ELSE {})
    \cup (IF genIndexActive /\ Mutant # "MissingGenIndexEdge" THEN {1, 2, 3} ELSE {})

StepReach(R) ==
  LET byEdge  == {d \in durSegs : \E s \in R : <<s, d>> \in edges}
      byFrame == {x \in durSegs : \E r \in R : x \in FrameOf(r)}
  IN (R \cap durSegs) \cup byEdge \cup byFrame

Reach(roots) ==
  LET r0 == roots \cap durSegs
      r1 == StepReach(r0)
      r2 == StepReach(r1)
      r3 == StepReach(r2)
  IN StepReach(r3)

RetireRunA ==
  /\ runRefA = 2
  /\ runRefA' = 0
  /\ UNCHANGED <<durSegs, createdSegs, runRefB, genIndexActive, crossTxRefActive, edges,
                 quarantine, fkLocks, liveV2Writer, v2LiveRef, gcEpoch, gcState, writer,
                 everDeletedSegment, everCollectedVerdict, everCommitCollected,
                 everRetryableConflict, everMarkToSweepConflict,
                 staleGcDeleted, gcDeletedWithV2>>

RetireGenIndex ==
  /\ genIndexActive
  /\ genIndexActive' = FALSE
  /\ UNCHANGED <<durSegs, createdSegs, runRefA, runRefB, crossTxRefActive, edges,
                 quarantine, fkLocks, liveV2Writer, v2LiveRef, gcEpoch, gcState, writer,
                 everDeletedSegment, everCollectedVerdict, everCommitCollected,
                 everRetryableConflict, everMarkToSweepConflict,
                 staleGcDeleted, gcDeletedWithV2>>

StartV2Writer ==
  /\ ~liveV2Writer
  /\ 1 \in durSegs
  /\ liveV2Writer' = TRUE
  /\ v2LiveRef' = 1
  /\ UNCHANGED <<durSegs, createdSegs, runRefA, runRefB, genIndexActive, crossTxRefActive, edges,
                 quarantine, fkLocks, gcEpoch, gcState, writer,
                 everDeletedSegment, everCollectedVerdict, everCommitCollected,
                 everRetryableConflict, everMarkToSweepConflict,
                 staleGcDeleted, gcDeletedWithV2>>

StopV2Writer ==
  /\ liveV2Writer
  /\ liveV2Writer' = FALSE
  /\ v2LiveRef' = 0
  /\ UNCHANGED <<durSegs, createdSegs, runRefA, runRefB, genIndexActive, crossTxRefActive, edges,
                 quarantine, fkLocks, gcEpoch, gcState, writer,
                 everDeletedSegment, everCollectedVerdict, everCommitCollected,
                 everRetryableConflict, everMarkToSweepConflict,
                 staleGcDeleted, gcDeletedWithV2>>

(* Writer prepares segment 4 referencing segment 1 before locking or moving runRefB. *)
WriterStage ==
  /\ writer.phase = "idle"
  /\ runRefB = 0
  /\ IF 1 \notin durSegs
     THEN IF Mutant = "WriterIgnoresCollected"
          THEN /\ durSegs' = durSegs \cup {4}
               /\ createdSegs' = createdSegs \cup {4}
               /\ quarantine' = quarantine \cup {4}
               /\ writer' = [phase |-> "staged", target |-> 1, locked |-> FALSE]
               /\ UNCHANGED <<runRefA, runRefB, genIndexActive, crossTxRefActive, edges, fkLocks,
                              liveV2Writer, v2LiveRef, gcEpoch, gcState, everDeletedSegment,
                              everCollectedVerdict, everCommitCollected, everRetryableConflict,
                              everMarkToSweepConflict, staleGcDeleted, gcDeletedWithV2>>
          ELSE /\ writer' = [phase |-> "collected", target |-> 1, locked |-> FALSE]
               /\ everCollectedVerdict' = TRUE
               /\ UNCHANGED <<durSegs, createdSegs, runRefA, runRefB, genIndexActive,
                              crossTxRefActive, edges, quarantine, fkLocks, liveV2Writer,
                              v2LiveRef, gcEpoch, gcState, everDeletedSegment,
                              everCommitCollected, everRetryableConflict,
                              everMarkToSweepConflict, staleGcDeleted, gcDeletedWithV2>>
     ELSE /\ durSegs' = durSegs \cup {4}
          /\ createdSegs' = createdSegs \cup {4}
          /\ quarantine' = IF Mutant = "DeleteWithoutQuarantine"
                           THEN quarantine
                           ELSE quarantine \cup {4}
          /\ writer' = [phase |-> "staged", target |-> 1, locked |-> FALSE]
          /\ UNCHANGED <<runRefA, runRefB, genIndexActive, crossTxRefActive, edges, fkLocks,
                         liveV2Writer, v2LiveRef, gcEpoch, gcState, everDeletedSegment,
                         everCollectedVerdict, everCommitCollected, everRetryableConflict,
                         everMarkToSweepConflict, staleGcDeleted, gcDeletedWithV2>>

(* Optional FK / key-share lock acquisition between WriterStage and WriterCommit. *)
WriterLockFk ==
  /\ writer.phase = "staged"
  /\ ~writer.locked
  /\ IF 1 \notin durSegs /\ Mutant # "WriterIgnoresCollected"
     THEN /\ writer' = [phase |-> "collected", target |-> 1, locked |-> FALSE]
          /\ everCollectedVerdict' = TRUE
          /\ everCommitCollected' = TRUE
          /\ quarantine' = quarantine \ {4}
          /\ UNCHANGED <<durSegs, createdSegs, runRefA, runRefB, genIndexActive,
                         crossTxRefActive, edges, fkLocks, liveV2Writer, v2LiveRef,
                         gcEpoch, gcState, everDeletedSegment, everRetryableConflict,
                         everMarkToSweepConflict, staleGcDeleted, gcDeletedWithV2>>
     ELSE /\ fkLocks' = IF Mutant = "NoFkConcurrentReref"
                        THEN fkLocks
                        ELSE fkLocks \cup {1}
          /\ writer' = [writer EXCEPT !.locked = TRUE]
          /\ UNCHANGED <<durSegs, createdSegs, runRefA, runRefB, genIndexActive,
                         crossTxRefActive, edges, quarantine, liveV2Writer, v2LiveRef,
                         gcEpoch, gcState, everDeletedSegment, everCollectedVerdict,
                         everCommitCollected, everRetryableConflict,
                         everMarkToSweepConflict, staleGcDeleted, gcDeletedWithV2>>

WriterCommit ==
  /\ writer.phase = "staged"
  /\ IF 1 \notin durSegs /\ Mutant \notin {"NoFkConcurrentReref", "WriterIgnoresCollected"}
     THEN /\ writer' = [phase |-> "collected", target |-> 1, locked |-> FALSE]
          /\ everCollectedVerdict' = TRUE
          /\ everCommitCollected' = TRUE
          /\ quarantine' = quarantine \ {4}
          /\ fkLocks' = fkLocks \ {1}
          /\ UNCHANGED <<durSegs, createdSegs, runRefA, runRefB, genIndexActive, crossTxRefActive,
                         edges, liveV2Writer, v2LiveRef, gcEpoch, gcState, everDeletedSegment,
                         everRetryableConflict, everMarkToSweepConflict, staleGcDeleted,
                         gcDeletedWithV2>>
     ELSE /\ runRefB' = 4
          /\ crossTxRefActive' = TRUE
          /\ edges' = IF Mutant = "MissingCrossTxEdge"
                      THEN edges
                      ELSE edges \cup {<<4, 1>>}
          /\ writer' = [phase |-> "done", target |-> 1, locked |-> FALSE]
          /\ quarantine' = quarantine \ {4}
          /\ fkLocks' = fkLocks \ {1}
          /\ UNCHANGED <<durSegs, createdSegs, runRefA, genIndexActive, liveV2Writer, v2LiveRef,
                         gcEpoch, gcState, everDeletedSegment, everCollectedVerdict,
                         everCommitCollected, everRetryableConflict, everMarkToSweepConflict,
                         staleGcDeleted, gcDeletedWithV2>>

(* Crash or abort leaves 4 unreferenced in durSegs until GC sweeps it. *)
WriterAbort ==
  /\ writer.phase = "staged"
  /\ writer' = [phase |-> "idle", target |-> 0, locked |-> FALSE]
  /\ quarantine' = quarantine \ {4}
  /\ fkLocks' = fkLocks \ {1}
  /\ UNCHANGED <<durSegs, createdSegs, runRefA, runRefB, genIndexActive, crossTxRefActive, edges,
                 liveV2Writer, v2LiveRef, gcEpoch, gcState, everDeletedSegment,
                 everCollectedVerdict, everCommitCollected, everRetryableConflict,
                 everMarkToSweepConflict, staleGcDeleted, gcDeletedWithV2>>

GcAcquireFence(g) ==
  /\ gcState[g].phase = "idle"
  /\ gcEpoch < MaxGcEpoch
  /\ IF liveV2Writer /\ Mutant # "GcWithLiveV2Writer"
     THEN /\ everRetryableConflict' = TRUE
          /\ UNCHANGED <<durSegs, createdSegs, runRefA, runRefB, genIndexActive, crossTxRefActive,
                         edges, quarantine, fkLocks, liveV2Writer, v2LiveRef, gcEpoch, gcState,
                         writer, everDeletedSegment, everCollectedVerdict, everCommitCollected,
                         everMarkToSweepConflict, staleGcDeleted, gcDeletedWithV2>>
     ELSE /\ gcEpoch' = gcEpoch + 1
          /\ gcState' = [gcState EXCEPT ![g] = [phase |-> "fenced", epoch |-> gcEpoch + 1, snapUnreach |-> {}]]
          /\ UNCHANGED <<durSegs, createdSegs, runRefA, runRefB, genIndexActive, crossTxRefActive,
                         edges, quarantine, fkLocks, liveV2Writer, v2LiveRef, writer,
                         everDeletedSegment, everCollectedVerdict, everCommitCollected,
                         everRetryableConflict, everMarkToSweepConflict, staleGcDeleted,
                         gcDeletedWithV2>>

GcMark(g) ==
  /\ gcState[g].phase = "fenced"
  /\ LET protected == Reach(MarkRoots) \cup (IF Mutant = "DeleteWithoutQuarantine" THEN {} ELSE quarantine)
         snap == durSegs \ protected
     IN gcState' = [gcState EXCEPT ![g] = [phase |-> "marked", epoch |-> @.epoch, snapUnreach |-> snap]]
  /\ UNCHANGED <<durSegs, createdSegs, runRefA, runRefB, genIndexActive, crossTxRefActive, edges,
                 quarantine, fkLocks, liveV2Writer, v2LiveRef, gcEpoch, writer, everDeletedSegment,
                 everCollectedVerdict, everCommitCollected, everRetryableConflict,
                 everMarkToSweepConflict, staleGcDeleted, gcDeletedWithV2>>

GcSweep(g) ==
  /\ gcState[g].phase = "marked"
  /\ LET cands     == gcState[g].snapUnreach \cap durSegs
         stale     == gcState[g].epoch < gcEpoch
         v2Blocked == liveV2Writer
         liveReach == IF Mutant = "NoDeleteRecheck" THEN {} ELSE Reach(MarkRoots)
         liveQuar  == IF Mutant = "DeleteWithoutQuarantine" THEN {} ELSE quarantine
         liveFk    == IF Mutant = "NoFkConcurrentReref" THEN {} ELSE fkLocks
         liveNow   == liveReach \cup liveQuar \cup liveFk
         SafeVictimSet(v) ==
           /\ v # {}
           /\ IF Mutant = "FrameDeletedInPart"
              THEN TRUE
              ELSE \A x \in v : (FrameOf(x) \cap durSegs) \subseteq v
           /\ IF Mutant = "NoDeleteRecheck"
              THEN TRUE
              ELSE ~\E e \in edges : e[1] \in (durSegs \ v) /\ e[2] \in v
           /\ (v \cap liveNow) = {}
     IN IF cands = {}
        THEN /\ gcState' = [gcState EXCEPT ![g] = IdleGc]
             /\ UNCHANGED <<durSegs, createdSegs, runRefA, runRefB, genIndexActive,
                            crossTxRefActive, edges, quarantine, fkLocks, liveV2Writer,
                            v2LiveRef, gcEpoch, writer, everDeletedSegment,
                            everCollectedVerdict, everCommitCollected,
                            everRetryableConflict, everMarkToSweepConflict,
                            staleGcDeleted, gcDeletedWithV2>>
        ELSE IF (stale /\ Mutant # "StaleGcDeletes") \/ (v2Blocked /\ Mutant # "GcWithLiveV2Writer")
             THEN /\ gcState' = [gcState EXCEPT ![g] = IdleGc]
                  /\ everRetryableConflict' = TRUE
                  /\ UNCHANGED <<durSegs, createdSegs, runRefA, runRefB, genIndexActive,
                                 crossTxRefActive, edges, quarantine, fkLocks, liveV2Writer,
                                 v2LiveRef, gcEpoch, writer, everDeletedSegment,
                                 everCollectedVerdict, everCommitCollected,
                                 everMarkToSweepConflict, staleGcDeleted, gcDeletedWithV2>>
             ELSE IF \E victims \in SUBSET cands : SafeVictimSet(victims)
                  THEN \E victims \in SUBSET cands :
                         /\ SafeVictimSet(victims)
                         /\ durSegs' = durSegs \ victims
                         /\ edges' = {e \in edges : e[1] \notin victims}
                         /\ gcState' = [gcState EXCEPT ![g] = IdleGc]
                         /\ everDeletedSegment' = TRUE
                         /\ staleGcDeleted' = (staleGcDeleted \/ stale)
                         /\ gcDeletedWithV2' = (gcDeletedWithV2 \/ v2Blocked)
                         /\ UNCHANGED <<createdSegs, runRefA, runRefB, genIndexActive,
                                        crossTxRefActive, quarantine, fkLocks, liveV2Writer,
                                        v2LiveRef, gcEpoch, writer, everCollectedVerdict,
                                        everCommitCollected, everRetryableConflict,
                                        everMarkToSweepConflict>>
                  ELSE /\ gcState' = [gcState EXCEPT ![g] = IdleGc]
                       /\ everRetryableConflict' = TRUE
                       /\ everMarkToSweepConflict' = (everMarkToSweepConflict \/ (runRefB = 4 /\ 1 \in cands))
                       /\ UNCHANGED <<durSegs, createdSegs, runRefA, runRefB, genIndexActive,
                                      crossTxRefActive, edges, quarantine, fkLocks,
                                      liveV2Writer, v2LiveRef, gcEpoch, writer,
                                      everDeletedSegment, everCollectedVerdict,
                                      everCommitCollected, staleGcDeleted, gcDeletedWithV2>>

Next ==
  \/ RetireRunA
  \/ RetireGenIndex
  \/ StartV2Writer
  \/ StopV2Writer
  \/ WriterStage
  \/ WriterLockFk
  \/ WriterCommit
  \/ WriterAbort
  \/ \E g \in GCs : GcAcquireFence(g) \/ GcMark(g) \/ GcSweep(g)

Spec == Init /\ [][Next]_vars

(************************************** properties *************************************)
TypeOK ==
  /\ durSegs \subseteq SegIds
  /\ createdSegs \subseteq SegIds
  /\ runRefA \in {0, 2}
  /\ runRefB \in {0, 4}
  /\ genIndexActive \in BOOLEAN
  /\ crossTxRefActive \in BOOLEAN
  /\ edges \subseteq AllEdges
  /\ quarantine \subseteq SegIds
  /\ fkLocks \subseteq {1}
  /\ liveV2Writer \in BOOLEAN
  /\ v2LiveRef \in {0, 1}
  /\ (liveV2Writer <=> v2LiveRef = 1)
  /\ gcEpoch \in 0..MaxGcEpoch
  /\ DOMAIN gcState = GCs
  /\ \A g \in GCs :
       /\ gcState[g].phase \in {"idle", "fenced", "marked"}
       /\ gcState[g].epoch \in 0..MaxGcEpoch
       /\ gcState[g].snapUnreach \subseteq SegIds
  /\ DOMAIN writer = {"phase", "target", "locked"}
  /\ writer.phase \in {"idle", "staged", "done", "collected"}
  /\ writer.target \in {0, 1}
  /\ writer.locked \in BOOLEAN
  /\ everDeletedSegment \in BOOLEAN
  /\ everCollectedVerdict \in BOOLEAN
  /\ everCommitCollected \in BOOLEAN
  /\ everRetryableConflict \in BOOLEAN
  /\ everMarkToSweepConflict \in BOOLEAN
  /\ staleGcDeleted \in BOOLEAN
  /\ gcDeletedWithV2 \in BOOLEAN

NoDanglingRef ==
  /\ (runRefA # 0 => runRefA \in durSegs)
  /\ (runRefB # 0 => runRefB \in durSegs)
  /\ (genIndexActive => 1 \in durSegs)
  /\ (runRefB = 4 => 1 \in durSegs)
  /\ (v2LiveRef # 0 => v2LiveRef \in durSegs)

NoDanglingEdge ==
  /\ \A e \in edges : e[1] \in durSegs => e[2] \in durSegs
  /\ (genIndexActive => ({1, 2, 3} \subseteq durSegs))
  /\ (crossTxRefActive => 1 \in durSegs)

RefOnlyDurable ==
  /\ (runRefA # 0 => runRefA \in durSegs)
  /\ (runRefB # 0 => runRefB \in durSegs)
  /\ (writer.phase = "staged" => 4 \in durSegs)

NoGcWithLiveV2Writer ==
  /\ ~gcDeletedWithV2
  /\ (v2LiveRef # 0 => v2LiveRef \in durSegs)

FrameDeletedWhole ==
  (1 \in createdSegs /\ 2 \in createdSegs) => ((1 \in durSegs) <=> (2 \in durSegs))

GcFenceMonotone == ~staleGcDeleted

(* Reachability / non-vacuity probes (each cfg expects violation). *)
P_NoCollect == ~everDeletedSegment
P_NoCollectedVerdict == ~everCollectedVerdict
P_NoCommitCollected == ~everCommitCollected
P_NoRetryableConflict == ~everRetryableConflict
P_NoMarkToSweepConflict == ~everMarkToSweepConflict
=========================================================================================
