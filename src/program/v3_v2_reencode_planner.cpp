#include "v3_v2_reencode_planner.h"

#include "../core/context_json_access.h"
#include "../core/sha256.h"
#include "canonical_json.h"
#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
#include "record_v3_codec.h"
#endif
#include "record_v3_peers.h"
#include "record_v3_tuple.h"
#include "record_v3_typed.h"
#include "transition_validator.h"

#include <algorithm>
#include <limits>
#include <queue>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace neograph::program::detail::memory_v3 {

namespace {

std::string digest_bytes(std::string_view id) {
    const auto digest = neograph::detail::sha256_digest(id);
    return std::string(reinterpret_cast<const char*>(digest.data()), digest.size());
}

void check_stream_kind_or_throw(const record_v3::SchemaData& schema, record_v3::StreamKind kind) {
    for (const auto& entry : schema.stream_kinds) {
        if (entry.kind == kind) return;
    }
    throw std::invalid_argument("Unknown v3 stream kind");
}

bool lineage_chain_is_valid(const V2LineageSnapshot& lineage,
                            std::vector<const ProgramRunLineage*>* out_chain = nullptr) {
    if (lineage.history.empty()) return false;
    std::map<std::string, const ProgramRunLineage*, std::less<>> by_head_id;
    for (const ProgramRunLineage& entry : lineage.history) {
        if (entry.owner_scope() != lineage.head.owner_scope() ||
            entry.lineage_id() != lineage.lineage_id) {
            return false;
        }
        if (!by_head_id.emplace(entry.id(), &entry).second) {
            // Identical duplicate history entries? If same canonical bytes, fail closed here because PK prevents duplicates.
            return false;
        }
    }
    const auto head_it = by_head_id.find(lineage.head.id());
    if (head_it == by_head_id.end()) {
        return false;
    }
    std::vector<const ProgramRunLineage*> reversed;
    reversed.reserve(lineage.history.size());
    std::set<std::string, std::less<>> visited;
    const ProgramRunLineage*           cur = head_it->second;
    while (cur != nullptr) {
        if (!visited.insert(cur->id()).second) {
            return false;  // cycle
        }
        reversed.push_back(cur);
        const auto& pred = cur->predecessor_head_id();
        if (!pred.has_value()) break;
        const auto pred_it = by_head_id.find(*pred);
        if (pred_it == by_head_id.end()) {
            return false;  // gap in history
        }
        cur = pred_it->second;
    }
    if (reversed.size() != lineage.history.size()) {
        return false;  // orphan unreachable history rows
    }
    std::reverse(reversed.begin(), reversed.end());
    if (!reversed.empty() && reversed.front()->predecessor_head_id().has_value()) {
        return false;
    }
    if (out_chain) {
        *out_chain = std::move(reversed);
    }
    return true;
}

bool validate_lineage_generations(const V2LineageSnapshot&                    lineage,
                                  const std::vector<const ProgramRunLineage*>& chain,
                                  std::vector<std::uint64_t>*                 out_gen_segments = nullptr,
                                  std::set<std::string, std::less<>>*         out_gen_runs     = nullptr,
                                  std::vector<const ProgramRunGeneration*>*   out_sorted_gens  = nullptr) {
    if (lineage.generations.empty()) return false;
    std::map<std::string, std::uint64_t, std::less<>> head_seq_by_id;
    for (std::size_t i = 0; i < chain.size(); ++i) {
        head_seq_by_id.emplace(chain[i]->id(), static_cast<std::uint64_t>(i + 1));
    }
    std::vector<const ProgramRunGeneration*> sorted_gens;
    sorted_gens.reserve(lineage.generations.size());
    for (const auto& gen : lineage.generations) {
        sorted_gens.push_back(&gen);
    }
    std::sort(sorted_gens.begin(), sorted_gens.end(),
              [](const ProgramRunGeneration* lhs, const ProgramRunGeneration* rhs) {
                  return lhs->generation() < rhs->generation();
              });
    if (lineage.head.active_generation() != sorted_gens.size() ||
        lineage.head.active_generation_id() != sorted_gens.back()->id()) {
        return false;
    }
    std::vector<std::uint64_t>         gen_segs;
    std::set<std::string, std::less<>> gen_runs;
    std::set<std::uint64_t>            used_segments;
    for (std::size_t i = 0; i < sorted_gens.size(); ++i) {
        const ProgramRunGeneration& gen = *sorted_gens[i];
        const std::uint64_t expected_g = static_cast<std::uint64_t>(i + 1);
        if (gen.generation() != expected_g || gen.lineage_id() != lineage.lineage_id ||
            gen.owner_scope() != lineage.head.owner_scope()) {
            return false;
        }
        if (i > 0) {
            if (!gen.predecessor_generation_id() ||
                *gen.predecessor_generation_id() != sorted_gens[i - 1]->id()) {
                return false;
            }
            const auto rep = gen.replacement_receipt();
            const auto gm  = gen.graph_migration_receipt();
            const bool valid_rep = rep && rep->source_run_id() == sorted_gens[i - 1]->run_id();
            const bool valid_gm  = gm && gm->capsule().source_run_id() == sorted_gens[i - 1]->run_id();
            if (!valid_rep && !valid_gm) {
                return false;
            }
        }
        if (!gen_runs.insert(gen.run_id()).second) {
            return false;  // duplicate run_id across generations
        }
        const auto pub_it = lineage.generation_initial_publications.find(expected_g);
        if (pub_it == lineage.generation_initial_publications.end()) {
            return false;
        }
        const ProgramTransitionPublication& pub_init = pub_it->second;
        if (pub_init.run_record.journal_head() != pub_init.journal_record.id ||
            pub_init.run_record.owner_scope() != gen.owner_scope()) {
            return false;
        }
        if (!pub_init.run_lineage || !pub_init.run_generation ||
            pub_init.run_lineage->lineage_id() != lineage.lineage_id ||
            pub_init.run_generation->id() != gen.id() ||
            pub_init.run_record.run_id() != gen.run_id() ||
            pub_init.journal_record.run_id != gen.run_id()) {
            return false;
        }
        const auto seq_it = head_seq_by_id.find(pub_init.run_lineage->id());
        if (seq_it == head_seq_by_id.end()) {
            return false;
        }
        if (!used_segments.insert(seq_it->second).second) {
            return false;
        }
        gen_segs.push_back(seq_it->second);
    }
    if (out_gen_segments) *out_gen_segments = std::move(gen_segs);
    if (out_gen_runs) *out_gen_runs = std::move(gen_runs);
    if (out_sorted_gens) *out_sorted_gens = std::move(sorted_gens);
    return true;
}

bool is_superseded_predecessor_bound(
    const ProgramRunGeneration&                                         prev_gen,
    const ProgramRunGeneration&                                         next_gen,
    const V2RunSnapshot&                                                prev_run,
    const std::map<std::string, const ProgramRunLineage*, std::less<>>& head_by_id) {
    if (const auto rep = next_gen.replacement_receipt()) {
        if (rep->source_run_id() == prev_run.run_id &&
            rep->source_run_record_id() == prev_run.run_record.id() &&
            rep->source_journal_head() == prev_run.journal_record.id) {
            return true;
        }
    }
    if (const auto gm = next_gen.graph_migration_receipt()) {
        if (gm->capsule().source_run_id() == prev_run.run_id) {
            if (const auto h_it = head_by_id.find(gm->capsule().source_lineage_head_id());
                h_it != head_by_id.end()) {
                if (h_it->second->active_generation() == prev_gen.generation() &&
                    h_it->second->active_run_record_id() == prev_run.run_record.id() &&
                    h_it->second->active_journal_head() == prev_run.journal_record.id) {
                    return true;
                }
            }
        }
    }
    return false;
}

bool parse_and_match_head_publication(const V2RunSnapshot&          run,
                                      ProgramTransitionPublication* out_pub = nullptr) {
    if (run.last_publication_bytes.empty()) return false;
    try {
        ProgramTransitionPublication pub = ProgramTransitionPublication::parse(run.last_publication_bytes);
        if (pub.run_record.id() != run.run_record.id() ||
            pub.journal_record.id != run.journal_record.id ||
            pub.run_record.journal_head() != run.journal_record.id ||
            pub.run_record.run_id() != run.run_id) {
            return false;
        }
        if (out_pub) {
            *out_pub = std::move(pub);
        }
        return true;
    } catch (...) {
        return false;
    }
}

void collect_pub_dependencies(const ProgramTransitionPublication&       pub,
                              const std::optional<std::string>&         own_lineage_id,
                              const std::set<std::string, std::less<>>& own_member_runs,
                              std::set<std::string, std::less<>>&       req_lineages,
                              std::set<std::string, std::less<>>&       req_runs) {
    if (pub.fork_source_lineage && (!own_lineage_id || pub.fork_source_lineage->lineage_id() != *own_lineage_id)) {
        req_lineages.insert(pub.fork_source_lineage->lineage_id());
    }
    if (pub.recorded_replay_source_lineage &&
        (!own_lineage_id || pub.recorded_replay_source_lineage->lineage_id() != *own_lineage_id)) {
        req_lineages.insert(pub.recorded_replay_source_lineage->lineage_id());
    }
    if (const auto& fsrc = pub.run_record.fork_source_run_id();
        fsrc && !fsrc->empty() && own_member_runs.count(*fsrc) == 0) {
        req_runs.insert(*fsrc);
    }
    if (pub.recorded_replay_source && !pub.recorded_replay_source->run_id.empty() &&
        own_member_runs.count(pub.recorded_replay_source->run_id) == 0) {
        req_runs.insert(pub.recorded_replay_source->run_id);
    }
    if (pub.run_generation) {
        if (const auto rep = pub.run_generation->replacement_receipt();
            rep && !rep->source_run_id().empty() && own_member_runs.count(rep->source_run_id()) == 0) {
            req_runs.insert(rep->source_run_id());
        }
        if (const auto gm = pub.run_generation->graph_migration_receipt();
            gm && !gm->capsule().source_run_id().empty() &&
            own_member_runs.count(gm->capsule().source_run_id()) == 0) {
            req_runs.insert(gm->capsule().source_run_id());
        }
        if (const auto rst = pub.run_generation->runtime_state_transfer_receipt();
            rst && !rst->source_run_id().empty() && own_member_runs.count(rst->source_run_id()) == 0) {
            req_runs.insert(rst->source_run_id());
        }
    }
}

record_v3::Segment encode_unstreamed_or_single(
    const record_v3::CodecProfileTable&          profiles,
    const record_v3::ContainerRules&             rules,
    std::uint64_t                                profile_id,
    std::uint64_t                                index_in_frame,
    const std::vector<record_v3::SegmentEntry>&  entries,
    const record_v3::DictionarySet*              dictionaries) {
    const record_v3::CodecProfile&       profile      = profiles.at(profile_id);
    const record_v3::CodecConstruction   construction = record_v3::codec_construction(profile.codec_id, rules);
    if (construction == record_v3::CodecConstruction::None) {
        return record_v3::encode_segment(profile_id, index_in_frame, entries, profiles, rules);
    }
#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
    if (index_in_frame != 0) {
        throw std::logic_error("single-segment encoder called with non-zero index_in_frame");
    }
    if (dictionaries == nullptr) {
        throw record_v3::RecordV3Error(record_v3::RecordV3ErrorCode::UnknownProfile,
                                       "no dictionary set for streamed zstd re-encode");
    }
    if (!profile.dictionary_id.has_value() || !profile.level.has_value() ||
        !profile.window_log.has_value() || !profile.restart_frame_k.has_value()) {
        throw record_v3::RecordV3Error(record_v3::RecordV3ErrorCode::BadProfile,
                                       "streamed profile lacks compression parameters");
    }
    record_v3::FrameCompressor frame(
        *dictionaries, static_cast<std::uint32_t>(*profile.dictionary_id),
        record_v3::CodecSettings{static_cast<int>(*profile.level), *profile.window_log, *profile.restart_frame_k});
    return record_v3::encode_streamed_segment(frame, profile_id, 0, entries, profiles, rules);
#else
    (void)dictionaries;
    throw record_v3::RecordV3Error(record_v3::RecordV3ErrorCode::CodecUnavailable,
                                   "this build has no encoder for streamed zstd");
#endif
}

struct PendingPeer {
    record_v3::StreamKind kind       = record_v3::StreamKind::Lineage;
    std::uint64_t         subject    = 0;
    std::uint64_t         sequence   = 0;
    std::size_t           enc_seg    = 0;
};

struct RunPlanInput {
    std::uint64_t                                          owner_ordinal    = 0;
    std::uint64_t                                          run_ordinal      = 0;
    const V2RunSnapshot&                                   run;
    std::optional<std::uint64_t>                           own_lineage_ord;
    std::optional<std::string>                             own_lineage_id;
    std::map<std::string, ExistingLineageHead, std::less<>> local_lineage_heads;  // for own lineage: head_id -> locator+bytes
    std::optional<std::uint64_t>                           gen_ordinal;
    std::optional<std::uint64_t>                           gen_lineage_seq;
    std::optional<ProgramTransitionPublication>            pub_init;
    const LineageHeadLookup&                               lookup_lineage_head;
    const RunHeadLookup&                                   lookup_run_head;
    const record_v3::CodecProfileTable&                    profiles;
    const record_v3::ContainerRules&                       rules;
    std::uint64_t                                          profile_id       = 0;
    const record_v3::DictionarySet*                        dictionaries     = nullptr;
    bool                                                   allow_superseded_predecessor = false;
    std::size_t                                            shared_blob_threshold_bytes  = 0;
    record_v3::SharedBlobWriteMemo*                        blob_write_memo              = nullptr;
};

void append_staged_blobs(WritePlan&                                   out,
                         std::optional<record_v3::SharedBlobStager>&  stager,
                         const std::vector<std::vector<std::string>>& surviving) {
    if (!stager.has_value()) {
        return;
    }
    for (record_v3::StagedSharedBlob& blob : stager->take_staged_blobs(surviving)) {
        out.staged_blobs.push_back(std::move(blob));
    }
}

void plan_run_into_write_plan(const RunPlanInput&                 in,
                              WritePlan&                          out,
                              std::vector<PlannedReencodedStream>& out_reenc,
                              std::map<std::string, ExistingRunHead, std::less<>>& out_runs) {
    const V2RunSnapshot& run = in.run;
    if (!in.allow_superseded_predecessor && !transition::is_final(run.run_record.continuation().state)) {
        throw std::invalid_argument("Cannot re-encode a non-final v2 run");
    }
    if (run.has_active_lease) {
        throw std::invalid_argument("Cannot re-encode a leased v2 run");
    }
    if (run.last_publication_bytes.empty()) {
        throw std::invalid_argument("Cannot re-encode a v2 run with empty last_publication_bytes");
    }
    const ProgramTransitionPublication pub_head = ProgramTransitionPublication::parse(run.last_publication_bytes);
    if (pub_head.run_record.id() != run.run_record.id() ||
        pub_head.journal_record.id != run.journal_record.id ||
        pub_head.run_record.journal_head() != run.journal_record.id ||
        pub_head.run_record.run_id() != run.run_id) {
        throw std::invalid_argument("v2 last_publication_bytes disagrees with v2 head rows");
    }
    const std::uint64_t head_seq = run.journal_record.sequence;
    if (head_seq == 0) {
        throw std::invalid_argument("v2 run head sequence must be positive");
    }
    const bool has_two_segments = in.pub_init.has_value() && in.pub_init->journal_record.sequence < head_seq;
    const std::optional<std::uint64_t> init_seq =
        has_two_segments ? std::optional<std::uint64_t>(in.pub_init->journal_record.sequence) : std::nullopt;
    if (in.pub_init && in.pub_init->journal_record.sequence > head_seq) {
        throw std::invalid_argument("generation initial sequence exceeds head sequence");
    }

    const record_v3::SchemaData&   schema = record_v3::schema_data();
    const record_v3::RecordLimits  limits{in.rules.max_depth};

    auto resolve_lineage = [&](std::string_view lin_id, std::string_view head_id) -> ExistingLineageHead {
        if (in.own_lineage_ord && in.own_lineage_id && *in.own_lineage_id == lin_id) {
            const auto it = in.local_lineage_heads.find(head_id);
            if (it != in.local_lineage_heads.end()) {
                return it->second;
            }
        }
        const auto ext = in.lookup_lineage_head(lin_id, head_id);
        if (!ext) {
            throw std::invalid_argument("Cannot resolve external lineage head during v2 re-encode: " +
                                        std::string(lin_id));
        }
        return *ext;
    };

    auto add_synthetic_lineage_peers_for_pub =
        [&](record_v3::TransactionEncoder&     enc,
            const ProgramTransitionPublication& pub,
            const ProgramRunGeneration*         extra_gen,
            std::optional<std::uint64_t>        extra_gen_lin_seq,
            std::vector<PendingPeer>&           out_peers) {
            // Track added (lin_ord, seg_seq) -> encoder segment index so a publication referencing multiple
            // heads in the same or distinct lineages never adds the same peer twice.
            std::map<std::pair<std::uint64_t, std::uint64_t>, std::size_t> added_segs;
            auto ensure_peer_seg = [&](std::uint64_t lin_ord, std::uint64_t seg_seq) -> std::size_t {
                const auto key = std::make_pair(lin_ord, seg_seq);
                if (const auto it = added_segs.find(key); it != added_segs.end()) {
                    return it->second;
                }
                const std::size_t seg_idx = enc.add_segment(record_v3::StreamScope{
                    record_v3::StreamKind::Lineage, seg_seq, {}, {}});
                added_segs.emplace(key, seg_idx);
                out_peers.push_back(PendingPeer{record_v3::StreamKind::Lineage, lin_ord, seg_seq, seg_idx});
                return seg_idx;
            };
            std::set<std::string, std::less<>> added_gen_ids;
            std::set<std::string, std::less<>> added_lin_ids;
            const auto add_lin_head = [&](const ProgramRunLineage& lin, const ProgramRunGeneration* gen_here) {
                const ExistingLineageHead resolved = resolve_lineage(lin.lineage_id(), lin.id());
                const std::size_t seg_idx = ensure_peer_seg(resolved.lineage_ordinal, resolved.segment_sequence);
                if (gen_here != nullptr && added_gen_ids.insert(gen_here->id()).second) {
                    (void)enc.add_record(seg_idx, detail::RunGenerationAccess::canonical_bytes(*gen_here));
                }
                if (added_lin_ids.insert(lin.id()).second) {
                    const std::string_view bytes =
                        resolved.canonical_bytes.empty()
                            ? detail::RunLineageAccess::canonical_bytes(lin)
                            : std::string_view(resolved.canonical_bytes);
                    (void)enc.add_record(seg_idx, bytes);
                }
            };
            if (extra_gen != nullptr && extra_gen_lin_seq && in.own_lineage_ord) {
                const std::size_t seg_idx = ensure_peer_seg(*in.own_lineage_ord, *extra_gen_lin_seq);
                if (added_gen_ids.insert(extra_gen->id()).second) {
                    (void)enc.add_record(seg_idx, detail::RunGenerationAccess::canonical_bytes(*extra_gen));
                }
            }
            if (pub.run_lineage) {
                add_lin_head(*pub.run_lineage, nullptr);
            }
            if (pub.run_generation && in.own_lineage_ord && in.gen_lineage_seq) {
                const std::size_t seg_idx = ensure_peer_seg(*in.own_lineage_ord, *in.gen_lineage_seq);
                if (added_gen_ids.insert(pub.run_generation->id()).second) {
                    (void)enc.add_record(seg_idx, detail::RunGenerationAccess::canonical_bytes(*pub.run_generation));
                }
            }
            if (pub.fork_source_lineage) {
                add_lin_head(*pub.fork_source_lineage, nullptr);
            }
            if (pub.recorded_replay_source_lineage) {
                add_lin_head(*pub.recorded_replay_source_lineage, nullptr);
            }
        };

    auto finalize_peers_for_seg =
        [&](const record_v3::TransactionEncoder& enc,
            std::size_t                          enc_seg,
            const std::vector<PendingPeer>&      candidates,
            PlannedSegment&                      planned,
            std::vector<SegmentEdge>&            edges) {
            std::vector<record_v3::TransactionPeer> raw_peers;
            for (const std::size_t ref_seg : enc.peers(enc_seg)) {
                for (const PendingPeer& cand : candidates) {
                    if (cand.enc_seg == ref_seg) {
                        raw_peers.push_back(record_v3::TransactionPeer{cand.kind, cand.subject, cand.sequence});
                        break;
                    }
                }
            }
            if (!raw_peers.empty()) {
                planned.columns.peers = record_v3::sorted_transaction_peers(raw_peers);
                for (const record_v3::TransactionPeer& peer : planned.columns.peers) {
                    edges.push_back(SegmentEdge{
                        in.owner_ordinal,
                        planned.key,
                        record_v3::SegmentKey{peer.kind, peer.subject, peer.sequence},
                        EdgeKind::TransactionPeer});
                }
            }
        };

    auto add_cross_run_edge = [&](const record_v3::SegmentKey& src, std::string_view target_run_id) {
        if (target_run_id.empty() || target_run_id == run.run_id) return;
        std::optional<ExistingRunHead> target = in.lookup_run_head(target_run_id);
        if (!target) {
            if (const auto it = out_runs.find(target_run_id); it != out_runs.end()) {
                target = it->second;
            }
        }
        if (!target || target->run_ordinal == 0 || target->head_sequence == 0) return;
        const record_v3::SegmentKey dst{record_v3::StreamKind::Run, target->run_ordinal, target->head_sequence};
        if (src != dst) {
            out.edges.push_back(SegmentEdge{in.owner_ordinal, src, dst, EdgeKind::CrossTxRef});
        }
    };

    record_v3::CheckedRunPtr            init_visible_run;
    std::set<std::string, std::less<>>  init_event_ids;
    std::set<std::string, std::less<>>  init_command_ids;
    std::set<std::string, std::less<>>  init_effect_ids;
    std::set<std::string, std::less<>>  init_synth_ids;
    bool                                init_has_commands = false;

    if (has_two_segments) {
        const ProgramTransitionPublication&      pub_init = *in.pub_init;
        record_v3::TransactionEncoder            enc_init(limits, schema);
        std::optional<record_v3::SharedBlobStager> init_stager;
        if (in.shared_blob_threshold_bytes > 0) {
            init_stager.emplace(in.shared_blob_threshold_bytes, in.blob_write_memo);
            enc_init.set_shared_blob_stager(in.profiles.at(in.profile_id).container_version, &*init_stager);
        }
        std::vector<PendingPeer>            init_peers;
        add_synthetic_lineage_peers_for_pub(
            enc_init, pub_init,
            pub_init.run_generation ? &*pub_init.run_generation : nullptr,
            in.gen_lineage_seq, init_peers);
        const std::size_t run_seg = enc_init.add_segment(record_v3::StreamScope{
            record_v3::StreamKind::Run, *init_seq, {}, {}});
        const record_v3::SegmentRouter router = [run_seg](record_v3::StreamKind kind) -> std::optional<std::size_t> {
            if (kind == record_v3::StreamKind::Run) return run_seg;
            return std::nullopt;
        };
        const std::string pub_init_text = pub_init.serialize_canonical();
        (void)enc_init.add_record_tree(run_seg, pub_init_text, router);
        init_visible_run       = enc_init.visible_run(run_seg);
        auto entries           = enc_init.take_entries();
        auto init_blob_digests = enc_init.take_segment_blob_digests();
        append_staged_blobs(out, init_stager, {init_blob_digests.at(run_seg)});

        PlannedSegment planned_init;
        planned_init.key          = record_v3::SegmentKey{record_v3::StreamKind::Run, in.run_ordinal, *init_seq};
        planned_init.entries      = std::move(entries.at(run_seg));
        planned_init.blob_digests = std::move(init_blob_digests.at(run_seg));
        planned_init.segment      = encode_unstreamed_or_single(
            in.profiles, in.rules, in.profile_id, 0, planned_init.entries, in.dictionaries);
        finalize_peers_for_seg(enc_init, run_seg, init_peers, planned_init, out.edges);

        for (const auto& ev : pub_init.events) init_event_ids.insert(ev.id);
        for (const auto& cmd : pub_init.commands) {
            init_command_ids.insert(cmd.id());
            init_has_commands = true;
        }
        for (const auto& eff : pub_init.effects) {
            if (init_effect_ids.insert(eff.effect().effect_id()).second) {
                out.effect_rows.push_back(PlannedDigestRow{
                    in.owner_ordinal, in.run_ordinal, digest_bytes(eff.effect().effect_id()), *init_seq});
            }
        }
        for (const auto& syn : pub_init.child_synthesis_records) {
            if (init_synth_ids.insert(syn.id()).second) {
                out.synthesis_rows.push_back(PlannedDigestRow{
                    in.owner_ordinal, in.run_ordinal, digest_bytes(syn.id()), *init_seq});
            }
        }
        if (const auto& fsrc = pub_init.run_record.fork_source_run_id()) {
            add_cross_run_edge(planned_init.key, *fsrc);
        }
        if (pub_init.recorded_replay_source) {
            add_cross_run_edge(planned_init.key, pub_init.recorded_replay_source->run_id);
        }
        out.segments.push_back(std::move(planned_init));
    }

    // Strip items already embedded on S_init / pub_head and emit archival items on N.
    std::set<std::string, std::less<>> pub_head_event_ids;
    for (const auto& ev : pub_head.events) pub_head_event_ids.insert(ev.id);
    std::set<std::string, std::less<>> pub_head_command_ids;
    for (const auto& cmd : pub_head.commands) pub_head_command_ids.insert(cmd.id());
    std::set<std::string, std::less<>> pub_head_effect_ids;
    for (const auto& eff : pub_head.effects) pub_head_effect_ids.insert(eff.effect().effect_id());
    std::set<std::string, std::less<>> pub_head_synth_ids;
    for (const auto& syn : pub_head.child_synthesis_records) pub_head_synth_ids.insert(syn.id());

    std::vector<const ProgramEvent*> archived_events;
    for (const ProgramEvent& ev : run.events) {
        if (pub_head_event_ids.count(ev.id) == 0 && init_event_ids.count(ev.id) == 0) {
            archived_events.push_back(&ev);
        }
    }
    std::vector<const ProgramJavaScriptCommandJournalEntry*> archived_commands;
    for (const auto& cmd : run.commands) {
        if (pub_head_command_ids.count(cmd.id()) == 0 && init_command_ids.count(cmd.id()) == 0) {
            archived_commands.push_back(&cmd);
        }
    }
    std::vector<const ProgramEffectOutboxEntry*> archived_effects;
    for (const auto& eff : run.effects) {
        const std::string& eid = eff.effect().effect_id();
        if (pub_head_effect_ids.count(eid) == 0 && init_effect_ids.count(eid) == 0) {
            archived_effects.push_back(&eff);
        }
    }
    std::vector<const ProgramContextPublication*> archived_contexts;
    if (pub_head.context_publication) {
        if (run.contexts.empty() ||
            run.contexts.back().epoch.id() != pub_head.context_publication->epoch.id()) {
            throw std::invalid_argument("v2 context_log_v1 tail disagrees with last_publication_bytes");
        }
        for (std::size_t i = 0; i + 1 < run.contexts.size(); ++i) {
            archived_contexts.push_back(&run.contexts[i]);
        }
    } else {
        for (const auto& ctx : run.contexts) {
            archived_contexts.push_back(&ctx);
        }
    }
    std::vector<const HookOutboxEntry*> archived_hooks;
    {
        const std::size_t tail_count = pub_head.hook_outbox_entries.size();
        if (run.hooks.size() < tail_count) {
            throw std::invalid_argument("v2 hook_outbox_log_v1 shorter than last_publication_bytes hooks");
        }
        const std::size_t keep_count = run.hooks.size() - tail_count;
        for (std::size_t i = 0; i < tail_count; ++i) {
            if (run.hooks[keep_count + i].id() != pub_head.hook_outbox_entries[i].id()) {
                throw std::invalid_argument("v2 hook_outbox_log_v1 tail disagrees with last_publication_bytes");
            }
        }
        std::map<std::string, std::string, std::less<>> seen_hook_canon;
        for (std::size_t i = 0; i < keep_count; ++i) {
            const HookOutboxEntry& h     = run.hooks[i];
            std::string            canon = h.serialize_canonical();
            auto [it, inserted]          = seen_hook_canon.emplace(h.id(), canon);
            if (!inserted) {
                if (it->second != canon) {
                    throw std::invalid_argument("Conflicting duplicate HookOutboxEntry id in v2 log");
                }
                continue;
            }
            archived_hooks.push_back(&h);
        }
    }
    std::vector<const ProgramChildSynthesisRecord*> archived_syntheses;
    {
        std::map<std::string, std::string_view, std::less<>> seen_synth_canon;
        for (const auto& syn : run.syntheses) {
            if (pub_head_synth_ids.count(syn.id()) != 0) {
                continue;
            }
            const std::string_view canon = detail::ProgramChildSynthesisRecordAccess::canonical_bytes(syn);
            auto [it, inserted] = seen_synth_canon.emplace(syn.id(), canon);
            if (!inserted) {
                if (it->second != canon) {
                    throw std::invalid_argument("Conflicting duplicate ProgramChildSynthesisRecord id in v2 log");
                }
                continue;
            }
            archived_syntheses.push_back(&syn);
        }
    }
    const bool emit_archived_migration_plan =
        run.migration_plan.has_value() && !pub_head.migration_plan.has_value();

    // Sort capsules deterministically by source_lineage_head_id ASC.
    std::vector<const GraphMigrationCapsule*> sorted_capsules;
    sorted_capsules.reserve(run.capsules.size());
    for (const auto& cap : run.capsules) {
        if (cap.source_run_id() != run.run_id) {
            throw std::invalid_argument("v2 capsule source_run_id disagrees with run_id");
        }
        sorted_capsules.push_back(&cap);
    }
    std::sort(sorted_capsules.begin(), sorted_capsules.end(),
              [](const GraphMigrationCapsule* lhs, const GraphMigrationCapsule* rhs) {
                  return lhs->source_lineage_head_id() < rhs->source_lineage_head_id();
              });

    record_v3::TransactionEncoder            enc_head(limits, schema);
    std::optional<record_v3::SharedBlobStager> head_stager;
    if (in.shared_blob_threshold_bytes > 0) {
        head_stager.emplace(in.shared_blob_threshold_bytes, in.blob_write_memo);
        enc_head.set_shared_blob_stager(in.profiles.at(in.profile_id).container_version, &*head_stager);
    }
    std::vector<PendingPeer>      head_peers;
    add_synthetic_lineage_peers_for_pub(enc_head, pub_head, nullptr, std::nullopt, head_peers);

    record_v3::CheckedScope head_scope;
    head_scope.kind     = record_v3::StreamKind::Run;
    head_scope.sequence = head_seq;
    if (init_visible_run != nullptr) {
        head_scope.first_segment.push_back(init_visible_run);
    }
    const std::size_t head_run_seg = enc_head.add_segment(std::move(head_scope));
    const record_v3::SegmentRouter head_router =
        [head_run_seg](record_v3::StreamKind kind) -> std::optional<std::size_t> {
            if (kind == record_v3::StreamKind::Run) return head_run_seg;
            return std::nullopt;
        };
    for (const GraphMigrationCapsule* cap : sorted_capsules) {
        (void)enc_head.add_record(head_run_seg, detail::GraphMigrationAccess::canonical_bytes(*cap));
        out.capsule_rows.push_back(PlannedDigestRow{
            in.owner_ordinal, in.run_ordinal, digest_bytes(cap->source_lineage_head_id()), head_seq});
    }
    (void)enc_head.add_record_tree(head_run_seg, run.last_publication_bytes, head_router);

    bool emitted_archival_on_head = false;
    for (const ProgramEvent* ev : archived_events) {
        (void)enc_head.add_record(head_run_seg, ev->serialize_canonical());
        emitted_archival_on_head = true;
    }
    for (const ProgramJavaScriptCommandJournalEntry* cmd : archived_commands) {
        (void)enc_head.add_record(head_run_seg, detail::CommandJournalEntryAccess::canonical_bytes(*cmd));
        emitted_archival_on_head = true;
    }
    for (const ProgramEffectOutboxEntry* eff : archived_effects) {
        (void)enc_head.add_record(head_run_seg, detail::ProgramEffectOutboxEntryAccess::canonical_bytes(*eff));
        emitted_archival_on_head = true;
    }
    if (!archived_contexts.empty()) {
        emitted_archival_on_head = true;
        std::map<std::string, const ContextArtifact*, std::less<>> unique_artifacts;
        for (const ProgramContextPublication* ctx : archived_contexts) {
            for (const ContextArtifact& art : ctx->artifacts) {
                auto [it, inserted] = unique_artifacts.emplace(art.id(), &art);
                if (!inserted && it->second->serialize_canonical() != art.serialize_canonical()) {
                    throw std::invalid_argument("Conflicting duplicate ContextArtifact across v2 contexts");
                }
            }
        }
        for (const auto& [aid, art_ptr] : unique_artifacts) {
            (void)aid;
            (void)enc_head.add_record(head_run_seg, art_ptr->serialize_canonical());
        }
        for (const ProgramContextPublication* ctx : archived_contexts) {
            (void)enc_head.add_record(head_run_seg, ctx->epoch.serialize_canonical());
            (void)enc_head.add_record(head_run_seg, ctx->assembly_receipt.serialize_canonical());
        }
    }
    for (const HookOutboxEntry* h : archived_hooks) {
        (void)enc_head.add_record(head_run_seg, h->serialize_canonical());
        emitted_archival_on_head = true;
    }
    for (const ProgramChildSynthesisRecord* syn : archived_syntheses) {
        (void)enc_head.add_record(head_run_seg, detail::ProgramChildSynthesisRecordAccess::canonical_bytes(*syn));
        emitted_archival_on_head = true;
    }
    if (emit_archived_migration_plan) {
        (void)enc_head.add_record(head_run_seg, run.migration_plan->serialize_canonical());
        emitted_archival_on_head = true;
    }
    if (sorted_capsules.size() > 1) {
        emitted_archival_on_head = true;
    }

    auto head_entries      = enc_head.take_entries();
    auto head_blob_digests = enc_head.take_segment_blob_digests();
    append_staged_blobs(out, head_stager, {head_blob_digests.at(head_run_seg)});
    PlannedSegment planned_head;
    planned_head.key          = record_v3::SegmentKey{record_v3::StreamKind::Run, in.run_ordinal, head_seq};
    planned_head.entries      = std::move(head_entries.at(head_run_seg));
    planned_head.blob_digests = std::move(head_blob_digests.at(head_run_seg));
    planned_head.segment      = encode_unstreamed_or_single(
        in.profiles, in.rules, in.profile_id, 0, planned_head.entries, in.dictionaries);
    finalize_peers_for_seg(enc_head, head_run_seg, head_peers, planned_head, out.edges);

    if (has_two_segments) {
        out.edges.push_back(SegmentEdge{
            in.owner_ordinal,
            planned_head.key,
            record_v3::SegmentKey{record_v3::StreamKind::Run, in.run_ordinal, *init_seq},
            EdgeKind::FramePrefix});
    }
    if (const auto& fsrc = run.run_record.fork_source_run_id()) {
        add_cross_run_edge(planned_head.key, *fsrc);
    }
    if (pub_head.recorded_replay_source) {
        add_cross_run_edge(planned_head.key, pub_head.recorded_replay_source->run_id);
    }
    out.segments.push_back(std::move(planned_head));

    // Index rows pointing to N (excluding anything already indexed at S_init).
    std::set<std::string, std::less<>> head_effect_seen;
    for (const ProgramEffectOutboxEntry* eff : archived_effects) {
        const std::string& eid = eff->effect().effect_id();
        if (init_effect_ids.count(eid) == 0 && head_effect_seen.insert(eid).second) {
            out.effect_rows.push_back(
                PlannedDigestRow{in.owner_ordinal, in.run_ordinal, digest_bytes(eid), head_seq});
        }
    }
    for (const ProgramEffectOutboxEntry& eff : pub_head.effects) {
        const std::string& eid = eff.effect().effect_id();
        if (init_effect_ids.count(eid) == 0 && head_effect_seen.insert(eid).second) {
            out.effect_rows.push_back(
                PlannedDigestRow{in.owner_ordinal, in.run_ordinal, digest_bytes(eid), head_seq});
        }
    }
    std::set<std::string, std::less<>> head_synth_seen;
    for (const ProgramChildSynthesisRecord* syn : archived_syntheses) {
        if (init_synth_ids.count(syn->id()) == 0 && head_synth_seen.insert(syn->id()).second) {
            out.synthesis_rows.push_back(
                PlannedDigestRow{in.owner_ordinal, in.run_ordinal, digest_bytes(syn->id()), head_seq});
        }
    }
    for (const ProgramChildSynthesisRecord& syn : pub_head.child_synthesis_records) {
        if (init_synth_ids.count(syn.id()) == 0 && head_synth_seen.insert(syn.id()).second) {
            out.synthesis_rows.push_back(
                PlannedDigestRow{in.owner_ordinal, in.run_ordinal, digest_bytes(syn.id()), head_seq});
        }
    }

    PlannedRunMove run_move;
    run_move.run                  = in.run_ordinal;
    run_move.next.sequence        = head_seq;
    run_move.next.fence           = run.journal_record.continuation.fence;
    run_move.next.head_id         = run.journal_record.id;
    run_move.next.from_v2         = false;
    run_move.next.lease_id        = std::nullopt;
    run_move.next.lease_segment_sequence = std::nullopt;
    if (!pub_head.commands.empty() || !archived_commands.empty()) {
        run_move.next.latest_command_sequence = head_seq;
    } else if (init_has_commands) {
        run_move.next.latest_command_sequence = *init_seq;
    }
    out.run_moves.push_back(std::move(run_move));
    out_runs.emplace(run.run_id, ExistingRunHead{in.run_ordinal, head_seq});

    if (head_seq > 1 || emitted_archival_on_head) {
        out_reenc.push_back(PlannedReencodedStream{
            in.owner_ordinal,
            record_v3::StreamKind::Run,
            in.run_ordinal,
            head_seq,
            init_seq});
    }
}

void finalize_reencoded_write_plan(WritePlan& plan, std::uint64_t owner_ordinal) {
    std::sort(plan.edges.begin(), plan.edges.end());
    plan.edges.erase(std::unique(plan.edges.begin(), plan.edges.end()), plan.edges.end());

    plan.shared_blobs.clear();
    plan.shared_blobs.reserve(plan.staged_blobs.size());
    for (const record_v3::StagedSharedBlob& staged : plan.staged_blobs) {
        plan.shared_blobs.push_back(SharedBlobRow{owner_ordinal, staged.digest, staged.codec, staged.raw_bytes_len,
                                                  staged.max_rel_depth, staged.body});
    }
    std::sort(plan.shared_blobs.begin(), plan.shared_blobs.end(), [](const SharedBlobRow& a, const SharedBlobRow& b) {
        return std::tie(a.owner_ordinal, a.digest) < std::tie(b.owner_ordinal, b.digest);
    });
    plan.shared_blobs.erase(
        std::unique(plan.shared_blobs.begin(), plan.shared_blobs.end(),
                    [](const SharedBlobRow& a, const SharedBlobRow& b) {
                        return a.owner_ordinal == b.owner_ordinal && a.digest == b.digest;
                    }),
        plan.shared_blobs.end());

    plan.segment_blob_edges.clear();
    for (const PlannedSegment& seg : plan.segments) {
        for (const std::string& blob_digest : seg.blob_digests) {
            plan.segment_blob_edges.push_back(
                SegmentBlobEdge{owner_ordinal, seg.key.kind, seg.key.subject, seg.key.sequence, blob_digest});
        }
    }
    std::sort(plan.segment_blob_edges.begin(), plan.segment_blob_edges.end(),
              [](const SegmentBlobEdge& a, const SegmentBlobEdge& b) {
                  return std::tie(a.owner_ordinal, a.src_stream_kind, a.src_subject_ordinal, a.src_sequence,
                                  a.blob_digest) <
                         std::tie(b.owner_ordinal, b.src_stream_kind, b.src_subject_ordinal, b.src_sequence,
                                  b.blob_digest);
              });
    plan.segment_blob_edges.erase(
        std::unique(plan.segment_blob_edges.begin(), plan.segment_blob_edges.end(),
                    [](const SegmentBlobEdge& a, const SegmentBlobEdge& b) {
                        return std::tie(a.owner_ordinal, a.src_stream_kind, a.src_subject_ordinal, a.src_sequence,
                                        a.blob_digest) ==
                               std::tie(b.owner_ordinal, b.src_stream_kind, b.src_subject_ordinal, b.src_sequence,
                                        b.blob_digest);
                    }),
        plan.segment_blob_edges.end());
}

}  // namespace

ReencodeSelectionResult select_and_order_reencode_units(const ReencodeOwnerInventory& inventory) {
    ReencodeSelectionResult res;

    // 1. Seeded v3 streams are always skipped/untouched and counted up front.
    res.skipped_seeded_streams = inventory.existing_v3.seeded_v3_runs.size() +
                                 inventory.existing_v3.seeded_v3_lineages.size() +
                                 inventory.existing_v3.seeded_v3_relations.size();

    // Build mapping from run_id -> claiming lineage(s).
    std::map<std::string, std::vector<std::string>, std::less<>> lineages_claiming_run;
    std::map<std::string, std::set<std::string, std::less<>>, std::less<>> members_by_lineage;
    for (const auto& [lin_id, lin] : inventory.v2_lineages) {
        std::set<std::string, std::less<>> members;
        for (const auto& r_id : lin.member_run_ids) {
            if (!r_id.empty()) members.insert(r_id);
        }
        for (const auto& gen : lin.generations) {
            if (!gen.run_id().empty()) members.insert(gen.run_id());
        }
        for (const auto& r_id : members) {
            lineages_claiming_run[r_id].push_back(lin_id);
        }
        members_by_lineage.emplace(lin_id, std::move(members));
    }
    for (const auto& [run_id, run] : inventory.v2_runs) {
        if (run.lineage_id && !run.lineage_id->empty()) {
            const auto lin_it = inventory.v2_lineages.find(*run.lineage_id);
            if (lin_it != inventory.v2_lineages.end()) {
                auto& members = members_by_lineage[*run.lineage_id];
                if (members.insert(run_id).second) {
                    lineages_claiming_run[run_id].push_back(*run.lineage_id);
                }
            }
        }
    }

    struct CandidateUnit {
        SelectedReencodeUnit               unit;
        bool                               eligible = true;
        std::set<std::string, std::less<>> req_lineages;
        std::set<std::string, std::less<>> req_runs;
        std::set<std::size_t>              deps;        // unit indices that must precede this unit
        std::vector<std::size_t>           dependents;  // unit indices that depend on this unit
    };

    std::vector<CandidateUnit>              candidates;
    std::map<std::string, std::size_t, std::less<>> unit_by_lineage_id;
    std::map<std::string, std::size_t, std::less<>> unit_by_run_id;

    // 2. Classify v2 lineages.
    for (const auto& [lin_id, lin] : inventory.v2_lineages) {
        if (inventory.existing_v3.native_v3_lineages.count(lin_id) ||
            inventory.existing_v3.seeded_v3_lineages.count(lin_id)) {
            continue;
        }
        const auto& members = members_by_lineage.at(lin_id);
        std::vector<const ProgramRunLineage*>    chain;
        std::set<std::string, std::less<>>       gen_runs;
        std::vector<const ProgramRunGeneration*> sorted_gens;
        bool ok = lineage_chain_is_valid(lin, &chain) &&
                  validate_lineage_generations(lin, chain, nullptr, &gen_runs, &sorted_gens);
        if (ok && members != gen_runs) {
            ok = false;
        }
        std::set<std::string, std::less<>> req_lineages;
        std::set<std::string, std::less<>> req_runs;
        if (ok) {
            std::map<std::string, const ProgramRunLineage*, std::less<>> head_by_id;
            for (const ProgramRunLineage* h : chain) {
                head_by_id.emplace(h->id(), h);
            }
            std::map<std::string, std::size_t, std::less<>> gen_index_by_run_id;
            for (std::size_t i = 0; i < sorted_gens.size(); ++i) {
                gen_index_by_run_id.emplace(sorted_gens[i]->run_id(), i);
            }
            for (const auto& r_id : members) {
                if (lineages_claiming_run[r_id].size() > 1) {
                    ok = false;
                    break;
                }
                if (inventory.existing_v3.native_v3_runs.count(r_id) ||
                    inventory.existing_v3.seeded_v3_runs.count(r_id)) {
                    ok = false;
                    break;
                }
                const auto run_it = inventory.v2_runs.find(r_id);
                if (run_it == inventory.v2_runs.end()) {
                    ok = false;
                    break;
                }
                const V2RunSnapshot& r = run_it->second;
                if (r.has_active_lease) {
                    ok = false;
                    break;
                }
                const auto gi_it = gen_index_by_run_id.find(r_id);
                if (gi_it == gen_index_by_run_id.end()) {
                    ok = false;
                    break;
                }
                const std::size_t gi            = gi_it->second;
                const bool        is_active_gen = (gi + 1 == sorted_gens.size());
                if (is_active_gen) {
                    if (r.run_record.id() != lin.head.active_run_record_id() ||
                        r.journal_record.id != lin.head.active_journal_head() ||
                        !transition::is_final(r.run_record.continuation().state)) {
                        ok = false;
                        break;
                    }
                } else if (!transition::is_final(r.run_record.continuation().state)) {
                    // Superseded predecessor generations remain Running forever in real NeoGraph once
                    // replacement or graph migration advances the lineage head; re-encoding is safe iff
                    // no active lease exists and the successor generation binds this frozen head.
                    if (!is_superseded_predecessor_bound(*sorted_gens[gi], *sorted_gens[gi + 1], r, head_by_id)) {
                        ok = false;
                        break;
                    }
                }
                ProgramTransitionPublication pub_head{
                    r.run_record, r.journal_record, {}, {}, std::nullopt, {},
                    std::nullopt, std::nullopt, std::nullopt, std::nullopt, {}};
                if (!parse_and_match_head_publication(r, &pub_head)) {
                    ok = false;
                    break;
                }
                collect_pub_dependencies(pub_head, lin_id, members, req_lineages, req_runs);
            }
            if (ok) {
                for (const auto& [g, pub_init] : lin.generation_initial_publications) {
                    (void)g;
                    collect_pub_dependencies(pub_init, lin_id, members, req_lineages, req_runs);
                }
            }
        }
        if (!ok) {
            ++res.skipped_live_lineages;
            continue;
        }
        CandidateUnit cu;
        cu.unit.kind           = PlannedReencodeUnitKind::Lineage;
        cu.unit.id             = lin_id;
        cu.unit.member_run_ids.assign(members.begin(), members.end());
        cu.req_lineages        = std::move(req_lineages);
        cu.req_runs            = std::move(req_runs);
        const std::size_t idx  = candidates.size();
        unit_by_lineage_id.emplace(lin_id, idx);
        for (const auto& r_id : members) {
            unit_by_run_id.emplace(r_id, idx);
        }
        candidates.push_back(std::move(cu));
    }

    // 3. Classify solo v2 runs.
    for (const auto& [run_id, run] : inventory.v2_runs) {
        if (lineages_claiming_run.count(run_id) > 0) {
            continue;
        }
        if (run.lineage_id && !run.lineage_id->empty()) {
            ++res.skipped_live_runs;
            continue;
        }
        if (inventory.existing_v3.native_v3_runs.count(run_id) ||
            inventory.existing_v3.seeded_v3_runs.count(run_id)) {
            continue;
        }
        if (!transition::is_final(run.run_record.continuation().state) || run.has_active_lease) {
            ++res.skipped_live_runs;
            continue;
        }
        ProgramTransitionPublication pub_head{
            run.run_record, run.journal_record, {}, {}, std::nullopt, {},
            std::nullopt, std::nullopt, std::nullopt, std::nullopt, {}};
        if (!parse_and_match_head_publication(run, &pub_head) ||
            pub_head.run_lineage.has_value() || pub_head.run_generation.has_value()) {
            ++res.skipped_live_runs;
            continue;
        }
        CandidateUnit cu;
        cu.unit.kind          = PlannedReencodeUnitKind::SoloRun;
        cu.unit.id            = run_id;
        cu.unit.member_run_ids = {run_id};
        std::set<std::string, std::less<>> own_set{run_id};
        collect_pub_dependencies(pub_head, std::nullopt, own_set, cu.req_lineages, cu.req_runs);
        const std::size_t idx = candidates.size();
        unit_by_run_id.emplace(run_id, idx);
        candidates.push_back(std::move(cu));
    }

    // 4. Classify v2 relations.
    for (const auto& [parent_run_id, rel] : inventory.v2_relations) {
        if (inventory.existing_v3.native_v3_relations.count(parent_run_id) ||
            inventory.existing_v3.seeded_v3_relations.count(parent_run_id)) {
            continue;
        }
        bool ok = rel.head.closed() && rel.head.open_count() == 0 &&
                  rel.rows.size() == rel.head.count();
        std::set<std::string, std::less<>> req_runs;
        if (ok) {
            req_runs.insert(parent_run_id);
            std::set<std::string, std::less<>> seen_children;
            for (const ProgramChildRelation& row : rel.rows) {
                if (row.is_open() || row.parent_run_id() != parent_run_id ||
                    row.owner_scope() != rel.head.data().owner_scope ||
                    !seen_children.insert(row.child_run_id()).second) {
                    ok = false;
                    break;
                }
                const auto& cid = row.child_run_id();
                if (inventory.v2_runs.count(cid) || inventory.existing_v3.native_v3_runs.count(cid) ||
                    inventory.existing_v3.seeded_v3_runs.count(cid)) {
                    req_runs.insert(cid);
                }
            }
            if (inventory.v2_runs.count(parent_run_id) == 0 &&
                inventory.existing_v3.native_v3_runs.count(parent_run_id) == 0) {
                ok = false;
            }
        }
        if (!ok) {
            ++res.skipped_open_relations;
            continue;
        }
        CandidateUnit cu;
        cu.unit.kind = PlannedReencodeUnitKind::Relation;
        cu.unit.id   = parent_run_id;
        cu.req_runs  = std::move(req_runs);
        candidates.push_back(std::move(cu));
    }

    // 5. Resolve dependency edges & prune unsatisfied / dependent units to fixed point.
    auto note_dropped = [&](const CandidateUnit& cu) {
        switch (cu.unit.kind) {
            case PlannedReencodeUnitKind::Lineage: ++res.skipped_live_lineages; break;
            case PlannedReencodeUnitKind::SoloRun: ++res.skipped_live_runs; break;
            case PlannedReencodeUnitKind::Relation: ++res.skipped_open_relations; break;
        }
    };

    for (std::size_t idx = 0; idx < candidates.size(); ++idx) {
        CandidateUnit& cu = candidates[idx];
        for (const auto& lid : cu.req_lineages) {
            if (inventory.existing_v3.native_v3_lineages.count(lid)) {
                continue;
            }
            const auto dep_it = unit_by_lineage_id.find(lid);
            if (dep_it == unit_by_lineage_id.end()) {
                cu.eligible = false;
                break;
            }
            if (dep_it->second != idx && cu.deps.insert(dep_it->second).second) {
                candidates[dep_it->second].dependents.push_back(idx);
            }
        }
        if (!cu.eligible) {
            note_dropped(cu);
            continue;
        }
        for (const auto& rid : cu.req_runs) {
            if (inventory.existing_v3.native_v3_runs.count(rid)) {
                continue;
            }
            const auto dep_it = unit_by_run_id.find(rid);
            if (dep_it != unit_by_run_id.end()) {
                if (dep_it->second != idx && cu.deps.insert(dep_it->second).second) {
                    candidates[dep_it->second].dependents.push_back(idx);
                }
                continue;
            }
            // If rid exists anywhere in v2 or seeded v3 in this owner, it is live/leased/seeded/ineligible.
            if (inventory.v2_runs.count(rid) || inventory.existing_v3.seeded_v3_runs.count(rid) ||
                cu.unit.kind == PlannedReencodeUnitKind::Relation) {
                cu.eligible = false;
                break;
            }
        }
        if (!cu.eligible) {
            note_dropped(cu);
        }
    }

    // Fixed-point propagation of ineligibility along dependents.
    std::queue<std::size_t> drop_q;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        if (!candidates[i].eligible) drop_q.push(i);
    }
    while (!drop_q.empty()) {
        const std::size_t bad = drop_q.front();
        drop_q.pop();
        for (const std::size_t dep : candidates[bad].dependents) {
            if (candidates[dep].eligible) {
                candidates[dep].eligible = false;
                note_dropped(candidates[dep]);
                drop_q.push(dep);
            }
        }
    }

    // 6. Kahn topological sort over eligible units with lexicographic (kind, id) min-heap tie-breaking.
    struct HeapItem {
        std::uint8_t kind = 0;
        std::string  id;
        std::size_t  idx  = 0;
        bool operator>(const HeapItem& other) const noexcept {
            return std::tie(kind, id, idx) > std::tie(other.kind, other.id, other.idx);
        }
    };
    std::vector<std::size_t> indegree(candidates.size(), 0);
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        if (!candidates[i].eligible) continue;
        for (const std::size_t d : candidates[i].deps) {
            if (candidates[d].eligible) ++indegree[i];
        }
    }
    std::priority_queue<HeapItem, std::vector<HeapItem>, std::greater<HeapItem>> pq;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        if (candidates[i].eligible && indegree[i] == 0) {
            pq.push(HeapItem{static_cast<std::uint8_t>(candidates[i].unit.kind), candidates[i].unit.id, i});
        }
    }
    std::vector<bool> emitted(candidates.size(), false);
    while (!pq.empty()) {
        const HeapItem top = pq.top();
        pq.pop();
        emitted[top.idx] = true;
        res.ordered_units.push_back(candidates[top.idx].unit);
        for (const std::size_t dep : candidates[top.idx].dependents) {
            if (!candidates[dep].eligible) continue;
            if (--indegree[dep] == 0) {
                pq.push(HeapItem{static_cast<std::uint8_t>(candidates[dep].unit.kind), candidates[dep].unit.id, dep});
            }
        }
    }
    // Any remaining eligible nodes belong to a cycle; drop and account safely.
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        if (candidates[i].eligible && !emitted[i]) {
            note_dropped(candidates[i]);
        }
    }

    return res;
}

PlannedReencodeUnit plan_reencoded_lineage_unit(
    std::uint64_t                                          owner_ordinal,
    std::uint64_t                                          lineage_ordinal,
    const V2LineageSnapshot&                               lineage,
    const std::map<std::string, V2RunSnapshot, std::less<>>& runs,
    const std::function<std::uint64_t(std::string_view)>&  run_ordinal_of,
    const LineageHeadLookup&                               lookup_lineage_head,
    const RunHeadLookup&                                   lookup_run_head,
    const record_v3::CodecProfileTable&                    profiles,
    const record_v3::ContainerRules&                       rules,
    std::uint64_t                                          profile_id,
    const record_v3::DictionarySet*                        dictionaries,
    std::size_t                                            shared_blob_threshold_bytes,
    record_v3::SharedBlobWriteMemo*                        blob_write_memo) {
    if (owner_ordinal == 0 || lineage_ordinal == 0) {
        throw std::invalid_argument("plan_reencoded_lineage_unit requires positive ordinals");
    }
    const record_v3::SchemaData& schema = record_v3::schema_data();
    check_stream_kind_or_throw(schema, record_v3::StreamKind::Lineage);

    std::vector<const ProgramRunLineage*> chain;
    if (!lineage_chain_is_valid(lineage, &chain)) {
        throw std::invalid_argument("Lineage v2 history is broken or non-linear");
    }
    std::vector<std::uint64_t>         gen_segs;
    std::set<std::string, std::less<>> gen_runs;
    if (!validate_lineage_generations(lineage, chain, &gen_segs, &gen_runs)) {
        throw std::invalid_argument("Lineage v2 generations or initial publications are invalid");
    }
    if (lineage.head.id() != chain.back()->id()) {
        throw std::invalid_argument("Lineage v2 head disagrees with history tip");
    }

    std::vector<const ProgramRunGeneration*> sorted_gens;
    sorted_gens.reserve(lineage.generations.size());
    for (const auto& g : lineage.generations) sorted_gens.push_back(&g);
    std::sort(sorted_gens.begin(), sorted_gens.end(),
              [](const ProgramRunGeneration* lhs, const ProgramRunGeneration* rhs) {
                  return lhs->generation() < rhs->generation();
              });

    std::map<std::string, const ProgramRunLineage*, std::less<>> head_by_id;
    for (const ProgramRunLineage* h : chain) {
        head_by_id.emplace(h->id(), h);
    }
    for (std::size_t i = 0; i < sorted_gens.size(); ++i) {
        const auto run_it = runs.find(sorted_gens[i]->run_id());
        if (run_it == runs.end()) {
            throw std::invalid_argument("Lineage v2 generation names missing run snapshot");
        }
        const V2RunSnapshot& r = run_it->second;
        if (r.has_active_lease) {
            throw std::invalid_argument("Cannot re-encode a lineage with an active execution lease");
        }
        if (i + 1 == sorted_gens.size()) {
            if (r.run_record.id() != lineage.head.active_run_record_id() ||
                r.journal_record.id != lineage.head.active_journal_head() ||
                !transition::is_final(r.run_record.continuation().state)) {
                throw std::invalid_argument("Lineage v2 active generation is not in a matching final state");
            }
        } else if (!transition::is_final(r.run_record.continuation().state)) {
            if (!is_superseded_predecessor_bound(*sorted_gens[i], *sorted_gens[i + 1], r, head_by_id)) {
                throw std::invalid_argument(
                    "Lineage v2 non-final predecessor generation is not bound by successor receipt");
            }
        }
    }

    std::map<std::uint64_t, const ProgramRunGeneration*> gen_by_lin_seq;
    for (std::size_t i = 0; i < sorted_gens.size(); ++i) {
        gen_by_lin_seq.emplace(gen_segs[i], sorted_gens[i]);
    }

    const record_v3::CodecProfile&     profile      = profiles.at(profile_id);
    const record_v3::CodecConstruction construction = record_v3::codec_construction(profile.codec_id, rules);
    const std::uint64_t                restart_k    = profile.restart_frame_k.value_or(1);

    PlannedReencodeUnit out;
    record_v3::TransactionEncoder            lin_encoder(record_v3::RecordLimits{rules.max_depth}, schema);
    std::optional<record_v3::SharedBlobStager> lin_stager;
    if (shared_blob_threshold_bytes > 0) {
        lin_stager.emplace(shared_blob_threshold_bytes, blob_write_memo);
        lin_encoder.set_shared_blob_stager(profile.container_version, &*lin_stager);
    }
    record_v3::CheckedRunPtr      first_lin_run;
    std::vector<record_v3::CheckedRunPtr> frame_lin_runs;
    std::optional<std::uint64_t>  prev_index_in_frame;

#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
    std::unique_ptr<record_v3::FrameCompressor> lin_compressor;
#endif

    struct StagedLineageSeg {
        std::size_t                enc_seg        = 0;
        std::uint64_t              seq            = 0;
        std::uint64_t              index_in_frame = 0;
        const ProgramRunLineage*   lin_entry      = nullptr;
        const ProgramRunGeneration* gen_ptr       = nullptr;
    };
    std::vector<StagedLineageSeg> staged_lin_segs;
    staged_lin_segs.reserve(chain.size());

    for (std::size_t i = 0; i < chain.size(); ++i) {
        const std::uint64_t          seq            = static_cast<std::uint64_t>(i + 1);
        const ProgramRunLineage&     lin_entry      = *chain[i];
        const auto                   gen_it         = gen_by_lin_seq.find(seq);
        const ProgramRunGeneration*  gen_ptr        = (gen_it != gen_by_lin_seq.end()) ? gen_it->second : nullptr;
        const std::uint64_t          index_in_frame =
            record_v3::next_index_in_frame(prev_index_in_frame, restart_k, false);
        prev_index_in_frame = index_in_frame;

        if (index_in_frame == 0) {
            frame_lin_runs.clear();
        }
        record_v3::CheckedScope scope;
        scope.kind     = record_v3::StreamKind::Lineage;
        scope.sequence = seq;
        if (seq > 1 && first_lin_run != nullptr) {
            scope.first_segment.push_back(first_lin_run);
        }
        scope.frame_prefix = frame_lin_runs;

        const std::size_t seg_idx = lin_encoder.add_segment(std::move(scope));
        if (gen_ptr != nullptr) {
            (void)lin_encoder.add_record(seg_idx, detail::RunGenerationAccess::canonical_bytes(*gen_ptr));
        }
        const std::string_view lin_bytes = detail::RunLineageAccess::canonical_bytes(lin_entry);
        (void)lin_encoder.add_record(seg_idx, lin_bytes);

        const record_v3::CheckedRunPtr vis = lin_encoder.visible_run(seg_idx);
        if (seq == 1) first_lin_run = vis;
        frame_lin_runs.push_back(vis);
        staged_lin_segs.push_back(StagedLineageSeg{seg_idx, seq, index_in_frame, &lin_entry, gen_ptr});
    }

    auto taken            = lin_encoder.take_entries();
    auto lin_blob_digests = lin_encoder.take_segment_blob_digests();
    if (lin_stager.has_value()) {
        std::vector<std::vector<std::string>> surviving;
        surviving.reserve(staged_lin_segs.size());
        for (const StagedLineageSeg& ss : staged_lin_segs) {
            surviving.push_back(lin_blob_digests.at(ss.enc_seg));
        }
        append_staged_blobs(out.write_plan, lin_stager, surviving);
    }
    for (const StagedLineageSeg& ss : staged_lin_segs) {
        PlannedSegment ps;
        ps.key          = record_v3::SegmentKey{record_v3::StreamKind::Lineage, lineage_ordinal, ss.seq};
        ps.entries      = std::move(taken.at(ss.enc_seg));
        ps.blob_digests = std::move(lin_blob_digests.at(ss.enc_seg));
        if (ss.gen_ptr != nullptr) {
            ps.columns.generation_ordinal = ss.gen_ptr->generation();
        }
        if (construction == record_v3::CodecConstruction::None) {
            ps.segment = record_v3::encode_segment(profile_id, ss.index_in_frame, ps.entries, profiles, rules);
        } else {
#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
            if (dictionaries == nullptr) {
                throw record_v3::RecordV3Error(record_v3::RecordV3ErrorCode::UnknownProfile,
                                               "no dictionary set for streamed zstd re-encode");
            }
            if (ss.index_in_frame == 0) {
                lin_compressor = std::make_unique<record_v3::FrameCompressor>(
                    *dictionaries, static_cast<std::uint32_t>(*profile.dictionary_id),
                    record_v3::CodecSettings{static_cast<int>(*profile.level), *profile.window_log,
                                             *profile.restart_frame_k});
            }
            ps.segment = record_v3::encode_streamed_segment(
                *lin_compressor, profile_id, ss.index_in_frame, ps.entries, profiles, rules);
#else
            throw record_v3::RecordV3Error(record_v3::RecordV3ErrorCode::CodecUnavailable,
                                           "this build has no encoder for streamed zstd");
#endif
        }
        if (ss.index_in_frame > 0 && ss.seq > 1) {
            out.write_plan.edges.push_back(SegmentEdge{
                owner_ordinal, ps.key,
                record_v3::SegmentKey{record_v3::StreamKind::Lineage, lineage_ordinal, ss.seq - 1},
                EdgeKind::FramePrefix});
        } else if (ss.index_in_frame == 0 && ss.seq > 1) {
            out.write_plan.edges.push_back(SegmentEdge{
                owner_ordinal, ps.key,
                record_v3::SegmentKey{record_v3::StreamKind::Lineage, lineage_ordinal, 1},
                EdgeKind::FramePrefix});
        }
        out.write_plan.segments.push_back(std::move(ps));
        out.produced_lineage_heads.emplace(
            std::make_pair(lineage.lineage_id, ss.lin_entry->id()),
            ExistingLineageHead{lineage_ordinal, ss.seq,
                                std::string(detail::RunLineageAccess::canonical_bytes(*ss.lin_entry))});
    }

    // Build own lineage head map for internal lookups when planning member runs.
    std::map<std::string, ExistingLineageHead, std::less<>> local_heads;
    for (const auto& [pair_key, val] : out.produced_lineage_heads) {
        local_heads.emplace(pair_key.second, val);
    }

    PlannedLineageMove lin_move;
    lin_move.lineage       = lineage_ordinal;
    lin_move.next.sequence = static_cast<std::uint64_t>(chain.size());
    lin_move.next.head_id  = lineage.head.id();
    lin_move.next.from_v2  = false;
    out.write_plan.lineage_moves.push_back(std::move(lin_move));

    // Plan each generation and member run in ascending generation order.
    std::optional<std::uint64_t> prev_lin_seq;
    std::optional<std::uint64_t> prev_run_ord;
    std::optional<std::uint64_t> prev_run_init_seq;

    for (std::size_t i = 0; i < sorted_gens.size(); ++i) {
        const ProgramRunGeneration& gen     = *sorted_gens[i];
        const std::uint64_t         g       = gen.generation();
        const std::uint64_t         lin_seq = gen_segs[i];
        const auto                  run_it  = runs.find(gen.run_id());
        if (run_it == runs.end()) {
            throw std::invalid_argument("Missing member run snapshot for generation");
        }
        const V2RunSnapshot&                run     = run_it->second;
        const std::uint64_t                 run_ord = run_ordinal_of(run.run_id);
        const ProgramTransitionPublication& pub_init = lineage.generation_initial_publications.at(g);
        const std::uint64_t                 init_seq = pub_init.journal_record.sequence;

        out.write_plan.run_lineages.emplace_back(run_ord, lineage_ordinal);
        out.write_plan.generation_rows.push_back(PlannedGenerationRow{
            owner_ordinal,
            lineage_ordinal,
            g,
            GenerationLocator{lin_seq, run_ord, init_seq}});

        const record_v3::SegmentKey lin_key{record_v3::StreamKind::Lineage, lineage_ordinal, lin_seq};
        const record_v3::SegmentKey init_run_key{record_v3::StreamKind::Run, run_ord, init_seq};
        if (g > 1 && prev_lin_seq && prev_run_ord && prev_run_init_seq) {
            const record_v3::SegmentKey prev_lin_key{record_v3::StreamKind::Lineage, lineage_ordinal, *prev_lin_seq};
            const record_v3::SegmentKey prev_run_key{record_v3::StreamKind::Run, *prev_run_ord, *prev_run_init_seq};
            out.write_plan.edges.push_back(SegmentEdge{owner_ordinal, lin_key, prev_lin_key, EdgeKind::CrossTxRef});
            out.write_plan.edges.push_back(SegmentEdge{owner_ordinal, init_run_key, prev_lin_key, EdgeKind::CrossTxRef});
            out.write_plan.edges.push_back(SegmentEdge{owner_ordinal, init_run_key, prev_run_key, EdgeKind::CrossTxRef});
        }
        auto add_receipt_run_edge = [&](const std::optional<std::string>& target_run_id) {
            if (!target_run_id || target_run_id->empty() || *target_run_id == run.run_id) return;
            std::optional<ExistingRunHead> target = lookup_run_head(*target_run_id);
            if (!target) {
                if (const auto it = out.produced_run_heads.find(*target_run_id); it != out.produced_run_heads.end()) {
                    target = it->second;
                }
            }
            if (target && target->run_ordinal != 0 && target->head_sequence != 0) {
                out.write_plan.edges.push_back(SegmentEdge{
                    owner_ordinal,
                    init_run_key,
                    record_v3::SegmentKey{record_v3::StreamKind::Run, target->run_ordinal, target->head_sequence},
                    EdgeKind::CrossTxRef});
            }
        };
        if (const auto rep = gen.replacement_receipt()) add_receipt_run_edge(rep->source_run_id());
        if (const auto gm = gen.graph_migration_receipt()) add_receipt_run_edge(gm->capsule().source_run_id());
        if (const auto rst = gen.runtime_state_transfer_receipt()) add_receipt_run_edge(rst->source_run_id());

        plan_run_into_write_plan(
            RunPlanInput{owner_ordinal,
                         run_ord,
                         run,
                         lineage_ordinal,
                         lineage.lineage_id,
                         local_heads,
                         g,
                         lin_seq,
                         pub_init,
                         lookup_lineage_head,
                         lookup_run_head,
                         profiles,
                         rules,
                         profile_id,
                         dictionaries,
                         (i + 1 < sorted_gens.size()),
                         shared_blob_threshold_bytes,
                         blob_write_memo},
            out.write_plan, out.reencoded_streams, out.produced_run_heads);

        prev_lin_seq      = lin_seq;
        prev_run_ord      = run_ord;
        prev_run_init_seq = init_seq;
    }

    finalize_reencoded_write_plan(out.write_plan, owner_ordinal);
    return out;
}

PlannedReencodeUnit plan_reencoded_solo_run_unit(
    std::uint64_t                       owner_ordinal,
    std::uint64_t                       run_ordinal,
    const V2RunSnapshot&                run,
    const LineageHeadLookup&            lookup_lineage_head,
    const RunHeadLookup&                lookup_run_head,
    const record_v3::CodecProfileTable& profiles,
    const record_v3::ContainerRules&    rules,
    std::uint64_t                       profile_id,
    const record_v3::DictionarySet*     dictionaries,
    std::size_t                         shared_blob_threshold_bytes,
    record_v3::SharedBlobWriteMemo*     blob_write_memo) {
    if (owner_ordinal == 0 || run_ordinal == 0) {
        throw std::invalid_argument("plan_reencoded_solo_run_unit requires positive ordinals");
    }
    if (run.lineage_id && !run.lineage_id->empty()) {
        throw std::invalid_argument("plan_reencoded_solo_run_unit called for a lineage-bound run");
    }
    PlannedReencodeUnit out;
    plan_run_into_write_plan(
        RunPlanInput{owner_ordinal,
                     run_ordinal,
                     run,
                     std::nullopt,
                     std::nullopt,
                     {},
                     std::nullopt,
                     std::nullopt,
                     std::nullopt,
                     lookup_lineage_head,
                     lookup_run_head,
                     profiles,
                     rules,
                     profile_id,
                     dictionaries,
                     false,
                     shared_blob_threshold_bytes,
                     blob_write_memo},
        out.write_plan, out.reencoded_streams, out.produced_run_heads);
    finalize_reencoded_write_plan(out.write_plan, owner_ordinal);
    return out;
}

PlannedReencodeUnit plan_reencoded_relation_unit(
    std::uint64_t                                          owner_ordinal,
    std::uint64_t                                          parent_run_ordinal,
    const V2RelationSnapshot&                              relation,
    const std::function<std::uint64_t(std::string_view)>&  run_ordinal_of,
    const RunHeadLookup&                                   lookup_run_head,
    const record_v3::CodecProfileTable&                    profiles,
    const record_v3::ContainerRules&                       rules,
    std::uint64_t                                          profile_id,
    const record_v3::DictionarySet*                        dictionaries,
    std::size_t                                            shared_blob_threshold_bytes,
    record_v3::SharedBlobWriteMemo*                        blob_write_memo) {
    if (owner_ordinal == 0 || parent_run_ordinal == 0) {
        throw std::invalid_argument("plan_reencoded_relation_unit requires positive ordinals");
    }
    if (!relation.head.closed() || relation.head.open_count() != 0) {
        throw std::invalid_argument("Cannot re-encode an open child relation set");
    }
    if (relation.rows.size() != relation.head.count()) {
        throw std::invalid_argument("v2 child relation head count disagrees with row count");
    }
    const std::uint64_t epoch = relation.head.epoch();
    if (epoch == 0) {
        throw std::invalid_argument("v2 closed child relation head has zero epoch");
    }

    std::vector<const ProgramChildRelation*> sorted_rows;
    sorted_rows.reserve(relation.rows.size());
    for (const ProgramChildRelation& r : relation.rows) {
        if (r.is_open() || r.parent_run_id() != relation.parent_run_id ||
            r.owner_scope() != relation.head.data().owner_scope) {
            throw std::invalid_argument("Invalid row inside v2 closed child relation");
        }
        sorted_rows.push_back(&r);
    }
    std::sort(sorted_rows.begin(), sorted_rows.end(),
              [](const ProgramChildRelation* lhs, const ProgramChildRelation* rhs) {
                  return lhs->ordinal() < rhs->ordinal();
              });

    const record_v3::SchemaData&             schema = record_v3::schema_data();
    record_v3::TransactionEncoder            enc(record_v3::RecordLimits{rules.max_depth}, schema);
    std::optional<record_v3::SharedBlobStager> rel_stager;
    if (shared_blob_threshold_bytes > 0) {
        rel_stager.emplace(shared_blob_threshold_bytes, blob_write_memo);
        enc.set_shared_blob_stager(profiles.at(profile_id).container_version, &*rel_stager);
    }
    const std::size_t             seg = enc.add_segment(record_v3::StreamScope{
        record_v3::StreamKind::Relation, epoch, {}, {}});

    PlannedReencodeUnit out;
    const RelationSubject rel_subj{parent_run_ordinal};
    const record_v3::SegmentKey rel_key{record_v3::StreamKind::Relation, parent_run_ordinal, epoch};

    std::optional<std::uint64_t> single_child_ordinal;
    for (const ProgramChildRelation* row : sorted_rows) {
        (void)enc.add_record(seg, detail::ChildRelationAccess::canonical_bytes(*row));
        const std::uint64_t child_ord = run_ordinal_of(row->child_run_id());
        if (sorted_rows.size() == 1 && epoch == 1) {
            single_child_ordinal = child_ord;
        }
        out.write_plan.child_rows.push_back(PlannedChildRow{owner_ordinal, rel_subj, child_ord, epoch});
        if (const auto child_head = lookup_run_head(row->child_run_id())) {
            out.write_plan.edges.push_back(SegmentEdge{
                owner_ordinal,
                rel_key,
                record_v3::SegmentKey{record_v3::StreamKind::Run, child_head->run_ordinal, child_head->head_sequence},
                EdgeKind::CrossTxRef});
        }
    }
    (void)enc.add_record(seg, detail::ChildRelationHeadAccess::canonical_bytes(relation.head));

    auto entries          = enc.take_entries();
    auto rel_blob_digests = enc.take_segment_blob_digests();
    append_staged_blobs(out.write_plan, rel_stager, {rel_blob_digests.at(seg)});
    PlannedSegment ps;
    ps.key                      = rel_key;
    ps.entries                  = std::move(entries.at(seg));
    ps.blob_digests             = std::move(rel_blob_digests.at(seg));
    ps.columns.child_run_ordinal = single_child_ordinal;
    ps.segment = encode_unstreamed_or_single(profiles, rules, profile_id, 0, ps.entries, dictionaries);
    out.write_plan.segments.push_back(std::move(ps));

    if (const auto parent_head = lookup_run_head(relation.parent_run_id)) {
        out.write_plan.edges.push_back(SegmentEdge{
            owner_ordinal,
            rel_key,
            record_v3::SegmentKey{record_v3::StreamKind::Run, parent_head->run_ordinal, parent_head->head_sequence},
            EdgeKind::CrossTxRef});
    }

    PlannedRelationMove rel_move;
    rel_move.subject      = rel_subj;
    rel_move.next.sequence = epoch;
    rel_move.next.head_id  = relation.head.id();
    rel_move.next.from_v2  = false;
    out.write_plan.relation_moves.push_back(std::move(rel_move));

    if (epoch > 1 || sorted_rows.size() > 1) {
        out.reencoded_streams.push_back(PlannedReencodedStream{
            owner_ordinal, record_v3::StreamKind::Relation, parent_run_ordinal, epoch, std::nullopt});
    }

    finalize_reencoded_write_plan(out.write_plan, owner_ordinal);
    return out;
}

ProgramContextPublication parse_v2_context_publication_bytes(std::string_view        bytes,
                                                             const ProgramRunRecord& run) {
    const auto encoded = detail::parse_json_strict(bytes);
    if (!encoded.is_object()) {
        throw std::invalid_argument("Stored Program context publication must be an object");
    }
    detail::reject_unknown_fields(encoded, "Stored Program context publication",
                                  {"epoch", "artifacts", "assembly_receipt"});
    if (!encoded.contains("epoch") || !encoded.contains("artifacts") ||
        !encoded.contains("assembly_receipt") || !encoded.at("artifacts").is_array()) {
        throw std::invalid_argument("Stored Program context publication is incomplete");
    }
    auto epoch = neograph::detail::ContextEpochAccess::parse_json(encoded.at("epoch"));
    std::vector<ContextArtifact> artifacts;
    artifacts.reserve(encoded.at("artifacts").size());
    for (const auto& artifact : encoded.at("artifacts")) {
        artifacts.push_back(neograph::detail::ContextArtifactAccess::parse_json(artifact));
    }
    auto receipt = neograph::detail::ContextAssemblyReceiptAccess::parse_json(
        encoded.at("assembly_receipt"), epoch, artifacts);
    ProgramContextPublication context{std::move(epoch), std::move(artifacts), std::move(receipt)};
    validate_program_context_publication(context, run);
    return context;
}

void populate_native_v3_lineage_heads(
    const V3LayoutSource&                                          layout,
    const V3CodecEnv&                                              env,
    std::uint64_t                                                  owner_ordinal,
    std::string_view                                               lineage_id,
    std::map<std::pair<std::string, std::string>, ExistingLineageHead>& cache,
    std::set<std::string, std::less<>>&                            loaded_lineages) {
    if (owner_ordinal == 0 || loaded_lineages.count(lineage_id) != 0) {
        return;
    }
    const auto lin_ord = layout.find_lineage(owner_ordinal, lineage_id);
    if (!lin_ord) {
        return;
    }
    const auto ref = layout.lineage_ref(*lin_ord);
    if (!ref || ref->from_v2) {
        return;
    }
    loaded_lineages.emplace(lineage_id);
    with_v3_read_scope(layout, [&](V3ScopedLayout scoped_layout) {
        replay_v3_lineage_stream_each(scoped_layout, env, *lin_ord, [&](const LineageSegmentContent& lc) {
            if (!lc.head) return;
            cache.insert_or_assign(
                std::make_pair(std::string(lineage_id), lc.head->id()),
                ExistingLineageHead{*lin_ord, lc.sequence,
                                    std::string(detail::RunLineageAccess::canonical_bytes(*lc.head))});
        });
    });
}

std::optional<ExistingRunHead> lookup_native_v3_run_head(
    const V3LayoutSource&                            layout,
    std::uint64_t                                    owner_ordinal,
    std::string_view                                 run_id,
    std::map<std::string, ExistingRunHead, std::less<>>& cache) {
    if (const auto it = cache.find(run_id); it != cache.end()) {
        return it->second;
    }
    if (owner_ordinal == 0) {
        return std::nullopt;
    }
    const auto run_ord = layout.find_run(owner_ordinal, run_id);
    if (!run_ord) {
        return std::nullopt;
    }
    const auto ref = layout.run_ref(*run_ord);
    if (!ref || ref->from_v2) {
        return std::nullopt;
    }
    const ExistingRunHead head{*run_ord, ref->sequence};
    cache.emplace(std::string(run_id), head);
    return head;
}

ProgramTransitionLegacyReencodeStatus compute_reencode_result_status(std::uint64_t reencoded_units,
                                                                 std::uint64_t remaining_units,
                                                                 std::uint64_t total_skipped) noexcept {
    if (reencoded_units == 0 && remaining_units == 0) {
        return ProgramTransitionLegacyReencodeStatus::NothingToReencode;
    }
    if (reencoded_units > 0 && remaining_units == 0 && total_skipped == 0) {
        return ProgramTransitionLegacyReencodeStatus::Completed;
    }
    return ProgramTransitionLegacyReencodeStatus::PartialProgress;
}

std::string format_reencode_detail(ProgramTransitionLegacyReencodeStatus status,
                                   std::uint64_t                     reencoded_runs,
                                   std::uint64_t                     reencoded_lineages,
                                   std::uint64_t                     reencoded_relations,
                                   std::uint64_t                     skipped_live,
                                   std::uint64_t                     skipped_seeded,
                                   std::uint64_t                     remaining_units) {
    const char* label = "unknown";
    switch (status) {
        case ProgramTransitionLegacyReencodeStatus::Completed:
            label = "completed";
            break;
        case ProgramTransitionLegacyReencodeStatus::NothingToReencode:
            label = "nothing_to_reencode";
            break;
        case ProgramTransitionLegacyReencodeStatus::PartialProgress:
            label = "partial_progress";
            break;
        case ProgramTransitionLegacyReencodeStatus::RequiresCurrentWriteFormat:
            label = "requires_write_format_v3";
            break;
    }
    return std::string(label) + ": runs=" + std::to_string(reencoded_runs) +
           " lineages=" + std::to_string(reencoded_lineages) +
           " relations=" + std::to_string(reencoded_relations) +
           " skipped_live=" + std::to_string(skipped_live) +
           " skipped_seeded=" + std::to_string(skipped_seeded) +
           " remaining=" + std::to_string(remaining_units);
}

}  // namespace neograph::program::detail::memory_v3
