------------------------------ MODULE GroupCommitContext ------------------------------
(***************************************************************************************)
(* Writer-side compression context protocol under group commit: take-out, post-COMMIT  *)
(* promote, drop on rollback/failure/crash, cache eviction under budget, and rehydrate *)
(* on miss or external write.                                                          *)
(*                                                                                     *)
(* Rules modelled:                                                                     *)
(*  - Taking a context out for a stream removes the stream entry while staged.         *)
(*  - A frame start (idx = 0) destroys any cached entry and takes no prior bytes.      *)
(*  - A mid-frame write hits only when cache[s] matches the transaction head (seq, tok);*)
(*    otherwise it destroys any stale entry and rehydrates from the transaction prefix.*)
(*  - Context promotions are queued per member during staging and applied only after   *)
(*    CommitOk succeeds; failed COMMIT, batch errors, savepoint rollbacks, and crashes *)
(*    never promote an uncommitted context.                                            *)
(*  - Ended frames (idx = FrameK - 1) are never retained in the cache.                 *)
(*  - Cache capacity is bounded by CacheCap via eviction on promote plus Evict.        *)
(***************************************************************************************)
EXTENDS Naturals, Sequences, FiniteSets, TLC

CONSTANTS
  Streams,         (* set of stream ids, e.g. {"s1", "s2"} *)
  Payloads,        (* set of segment payloads, e.g. {1, 2} *)
  FrameK,          (* restart frame period, >= 3 *)
  MaxSeq,          (* max segments per stream, e.g. 3 *)
  CacheCap,        (* max cached contexts, e.g. 1 *)
  MaxBatchMembers, (* max staged members per batch, e.g. 2 *)
  MaxFail,         (* max failed COMMIT / batch errors *)
  MaxCrash,        (* max crashes *)
  MaxExt,          (* max external writes outside this store *)
  Mutant           (* "none", "ContextPromotedBeforeCommit", "PromoteOnFailedCommit",
                      "KeepEndedFrame", "ReuseStaleAfterExternalWrite",
                      "SkipRehydrateOnEvict" *)

VARIABLES
  dur,             (* durable streams: [Streams -> Seq(SegRecord)] *)
  vol,             (* in-transaction streams (equals dur when idle) *)
  cache,           (* writer context cache: [Streams -> CtxRecord] *)
  batch,           (* "idle" or "open" *)
  pendingPromotes, (* queued post-COMMIT promotions: Seq([s |-> s, ctx |-> ctx]) *)
  batchLen,        (* members staged in open batch *)
  nextTok,         (* fresh write token generator *)
  failCnt,
  crashCnt,
  extCnt

vars == <<dur, vol, cache, batch, pendingPromotes, batchLen, nextTok, failCnt, crashCnt, extCnt>>

EmptyCtx ==
  [valid |-> FALSE, seq |-> 0, tok |-> 0, frameStart |-> 0, idx |-> 0, fed |-> <<>>, ended |-> FALSE]

FrameBytes(segs, startIdx, endIdx) ==
  [i \in 1..(endIdx - startIdx + 1) |-> segs[startIdx + i - 1].body]

CachedStreams(c) == {s \in Streams : c[s].valid}

DropOrEvictForInsert(c, target) ==
  IF c[target].valid THEN c
  ELSE IF Cardinality(CachedStreams(c)) < CacheCap THEN c
  ELSE LET victim == CHOOSE v \in CachedStreams(c) : TRUE IN
       [c EXCEPT ![victim] = EmptyCtx]

PromoteOne(c, s, ctx) ==
  IF ctx.ended /\ Mutant # "KeepEndedFrame"
  THEN [c EXCEPT ![s] = EmptyCtx]
  ELSE IF CacheCap = 0 THEN [c EXCEPT ![s] = EmptyCtx]
  ELSE LET base == DropOrEvictForInsert(c, s) IN
       [base EXCEPT ![s] = ctx]

RECURSIVE ApplyPromotes(_, _)
ApplyPromotes(c, ps) ==
  IF Len(ps) = 0 THEN c
  ELSE LET h == Head(ps)
           n == PromoteOne(c, h.s, h.ctx) IN
       ApplyPromotes(n, Tail(ps))

Init ==
  /\ dur = [s \in Streams |-> <<>>]
  /\ vol = [s \in Streams |-> <<>>]
  /\ cache = [s \in Streams |-> EmptyCtx]
  /\ batch = "idle"
  /\ pendingPromotes = <<>>
  /\ batchLen = 0
  /\ nextTok = 1
  /\ failCnt = 0
  /\ crashCnt = 0
  /\ extCnt = 0

BeginBatch ==
  /\ batch = "idle"
  /\ batch' = "open"
  /\ vol' = dur
  /\ pendingPromotes' = <<>>
  /\ batchLen' = 0
  /\ UNCHANGED <<dur, cache, nextTok, failCnt, crashCnt, extCnt>>

StageMemberCommit(s, body) ==
  /\ batch = "open"
  /\ batchLen < MaxBatchMembers
  /\ Len(vol[s]) < MaxSeq
  /\ LET prevSeq    == Len(vol[s])
         newSeq     == prevSeq + 1
         newIdx     == prevSeq % FrameK
         frameStart == newSeq - newIdx
         hitNormal  == /\ prevSeq >= 1
                       /\ cache[s].valid
                       /\ cache[s].seq = prevSeq
                       /\ cache[s].tok = vol[s][prevSeq].tok
         hit        == IF Mutant = "ReuseStaleAfterExternalWrite"
                       THEN cache[s].valid
                       ELSE hitNormal
         fed        == IF newIdx = 0 THEN <<body>>
                       ELSE IF hit THEN Append(cache[s].fed, body)
                       ELSE IF Mutant = "SkipRehydrateOnEvict" THEN <<body>>
                       ELSE Append(FrameBytes(vol[s], frameStart, prevSeq), body)
         tok        == nextTok
         seg        == [seq |-> newSeq, body |-> body, tok |-> tok,
                        frameStart |-> frameStart, idx |-> newIdx, streamBytes |-> fed]
         ctx        == [valid |-> TRUE, seq |-> newSeq, tok |-> tok, frameStart |-> frameStart,
                        idx |-> newIdx, fed |-> fed, ended |-> (newIdx = FrameK - 1)]
         takenCache == [cache EXCEPT ![s] = EmptyCtx]
     IN /\ vol' = [vol EXCEPT ![s] = Append(@, seg)]
        /\ nextTok' = nextTok + 1
        /\ batchLen' = batchLen + 1
        /\ IF Mutant = "ContextPromotedBeforeCommit"
           THEN /\ cache' = PromoteOne(takenCache, s, ctx)
                /\ pendingPromotes' = pendingPromotes
           ELSE /\ cache' = takenCache
                /\ pendingPromotes' = Append(pendingPromotes, [s |-> s, ctx |-> ctx])
        /\ UNCHANGED <<dur, batch, failCnt, crashCnt, extCnt>>

(* A staged member whose take-out dropped any cached entry for s, then rolled back to its savepoint. *)
StageMemberRollback(s) ==
  /\ batch = "open"
  /\ batchLen < MaxBatchMembers
  /\ cache' = [cache EXCEPT ![s] = EmptyCtx]
  /\ batchLen' = batchLen + 1
  /\ UNCHANGED <<dur, vol, batch, pendingPromotes, nextTok, failCnt, crashCnt, extCnt>>

CommitOk ==
  /\ batch = "open"
  /\ batchLen > 0
  /\ dur' = vol
  /\ cache' = ApplyPromotes(cache, pendingPromotes)
  /\ batch' = "idle"
  /\ pendingPromotes' = <<>>
  /\ batchLen' = 0
  /\ UNCHANGED <<vol, nextTok, failCnt, crashCnt, extCnt>>

CommitFailAmbiguous ==
  /\ batch = "open"
  /\ batchLen > 0
  /\ failCnt < MaxFail
  /\ failCnt' = failCnt + 1
  /\ \E reachedLog \in BOOLEAN :
       /\ dur' = IF reachedLog THEN vol ELSE dur
       /\ vol' = IF reachedLog THEN vol ELSE dur
  /\ cache' = IF Mutant = "PromoteOnFailedCommit"
              THEN ApplyPromotes(cache, pendingPromotes)
              ELSE cache
  /\ batch' = "idle"
  /\ pendingPromotes' = <<>>
  /\ batchLen' = 0
  /\ UNCHANGED <<nextTok, crashCnt, extCnt>>

BatchError ==
  /\ batch = "open"
  /\ batchLen > 0
  /\ failCnt < MaxFail
  /\ failCnt' = failCnt + 1
  /\ vol' = dur
  /\ batch' = "idle"
  /\ pendingPromotes' = <<>>
  /\ batchLen' = 0
  /\ UNCHANGED <<dur, cache, nextTok, crashCnt, extCnt>>

Evict(s) ==
  /\ cache[s].valid
  /\ cache' = [cache EXCEPT ![s] = EmptyCtx]
  /\ UNCHANGED <<dur, vol, batch, pendingPromotes, batchLen, nextTok, failCnt, crashCnt, extCnt>>

ExternalWrite(s, body) ==
  /\ batch = "idle"
  /\ extCnt < MaxExt
  /\ Len(dur[s]) < MaxSeq
  /\ extCnt' = extCnt + 1
  /\ LET prevSeq    == Len(dur[s])
         newSeq     == prevSeq + 1
         newIdx     == prevSeq % FrameK
         frameStart == newSeq - newIdx
         fed        == IF newIdx = 0 THEN <<body>>
                       ELSE Append(FrameBytes(dur[s], frameStart, prevSeq), body)
         seg        == [seq |-> newSeq, body |-> body, tok |-> nextTok,
                        frameStart |-> frameStart, idx |-> newIdx, streamBytes |-> fed]
     IN /\ dur' = [dur EXCEPT ![s] = Append(@, seg)]
        /\ vol' = [vol EXCEPT ![s] = Append(@, seg)]
        /\ nextTok' = nextTok + 1
        /\ UNCHANGED <<cache, batch, pendingPromotes, batchLen, failCnt, crashCnt>>

Crash ==
  /\ crashCnt < MaxCrash
  /\ crashCnt' = crashCnt + 1
  /\ vol' = dur
  /\ cache' = [s \in Streams |-> EmptyCtx]
  /\ batch' = "idle"
  /\ pendingPromotes' = <<>>
  /\ batchLen' = 0
  /\ UNCHANGED <<dur, nextTok, failCnt, extCnt>>

Next ==
  \/ BeginBatch
  \/ \E s \in Streams : \E b \in Payloads : StageMemberCommit(s, b)
  \/ \E s \in Streams : StageMemberRollback(s)
  \/ CommitOk
  \/ CommitFailAmbiguous
  \/ BatchError
  \/ \E s \in Streams : Evict(s)
  \/ \E s \in Streams : \E b \in Payloads : ExternalWrite(s, b)
  \/ Crash

Spec == Init /\ [][Next]_vars

(************************************** properties *************************************)
TypeOK ==
  /\ batch \in {"idle", "open"}
  /\ batchLen \in 0..MaxBatchMembers
  /\ failCnt \in 0..MaxFail
  /\ crashCnt \in 0..MaxCrash
  /\ extCnt \in 0..MaxExt
  /\ \A s \in Streams : Len(dur[s]) <= MaxSeq /\ Len(vol[s]) <= MaxSeq

NoContextAdvancesOverUncommittedSegment ==
  \A s \in Streams :
    cache[s].valid =>
      /\ cache[s].seq >= 1
      /\ cache[s].seq <= Len(dur[s])
      /\ dur[s][cache[s].seq].tok = cache[s].tok
      /\ dur[s][cache[s].seq].frameStart = cache[s].frameStart
      /\ cache[s].fed = dur[s][cache[s].seq].streamBytes

EndedFrameNeverCached ==
  \A s \in Streams : cache[s].valid => ~cache[s].ended

CacheRespectsBudget ==
  Cardinality(CachedStreams(cache)) <= CacheCap

DurableFrameBytesExact ==
  \A s \in Streams :
    \A k \in 1..Len(dur[s]) :
      dur[s][k].streamBytes = FrameBytes(dur[s], dur[s][k].frameStart, k)
=========================================================================================
