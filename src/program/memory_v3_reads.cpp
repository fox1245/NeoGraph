#include "memory_v3_reads.h"

#include "command_publication_head.h"
#include "transition_history_fold.h"

#include <algorithm>
#include <iterator>
#include <set>
#include <type_traits>
#include <utility>

namespace neograph::program::detail::memory_v3 {

using namespace record_v3;

namespace {

[[noreturn]] void corrupt(CorruptReason reason, const std::string& what) {
    throw StoredSegmentCorrupt(reason, "Stored v3 segment is corrupt: " + what);
}
[[noreturn]] void broken(HistoryReason reason, const std::string& what) {
    throw HistoryCorrupt(reason, "Stored v3 history is corrupt: " + what);
}

// A run that exists: its ordinals and its ref as they were when it was looked up. A run exists when its run ref exists
// (design 4.4); an ordinal alone, as a child named only in a relation row has, is not a run.
struct RunAt {
    std::uint64_t owner = 0;
    std::uint64_t run = 0;
    RunRef        ref;
};

// Which of the histories a read builds: a read that needs one does not build the others.
struct HistoryNeeds {
    bool contexts               = false;
    bool syntheses              = false;
    bool hooks                  = false;
    bool commands               = false;
    bool check_hook_transitions = false;
};

// The histories of one run that are folded over the whole run stream.
struct Histories {
    std::vector<ProgramContextPublication>             contexts;
    std::vector<ProgramChildSynthesisRecord>           syntheses;
    std::vector<HookOutboxEntry>                       hooks;
    std::vector<ProgramJavaScriptCommandJournalEntry>  commands;
    std::set<std::string, std::less<>>                 invalid_hook_invocations;
};

class Access {
public:
    Access(const V3CodecEnv& env, const V3LayoutSource& layout) noexcept : env_(env), layout_(layout) {}

    [[nodiscard]] const V3CodecEnv&     env() const noexcept { return env_; }
    [[nodiscard]] const V3LayoutSource& layout() const {
        ensure_scope();
        return layout_;
    }
    [[nodiscard]] V3ScopedLayout scoped_layout() const {
        ensure_scope();
        return scope_->layout();
    }

    void finish() const {
        if (scope_) {
            scope_->finish();
        }
    }

    [[nodiscard]] std::optional<std::uint64_t> owner(std::string_view scope) const {
        if (scope.empty()) return std::nullopt;
        return layout().find_owner(scope);
    }
    [[nodiscard]] std::optional<RunAt> run(std::string_view scope, std::string_view run_id) const {
        if (scope.empty() || run_id.empty()) return std::nullopt;
        const auto owner_ordinal = layout().find_owner(scope);
        if (!owner_ordinal) return std::nullopt;
        const auto run_ordinal = layout().find_run(*owner_ordinal, run_id);
        if (!run_ordinal) return std::nullopt;
        auto ref = layout().run_ref(*run_ordinal);
        if (!ref) return std::nullopt;
        return RunAt{*owner_ordinal, *run_ordinal, std::move(*ref)};
    }
    // The ordinal of a lineage the layout holds a ref for.
    [[nodiscard]] std::optional<std::pair<std::uint64_t, LineageRef>> lineage(std::string_view scope, std::string_view lineage_id) const {
        if (scope.empty() || lineage_id.empty()) return std::nullopt;
        const auto owner_ordinal = layout().find_owner(scope);
        if (!owner_ordinal) return std::nullopt;
        const auto ordinal = layout().find_lineage(*owner_ordinal, lineage_id);
        if (!ordinal) return std::nullopt;
        auto ref = layout().lineage_ref(*ordinal);
        if (!ref) return std::nullopt;
        return std::make_pair(*ordinal, std::move(*ref));
    }
    // A relation set: the parent's logical run, looked up by the id the validator passes.
    [[nodiscard]] std::optional<std::pair<std::uint64_t, RelationSubject>> relation_set(std::string_view scope,
                                                                                       std::string_view parent_run_id) const {
        if (scope.empty() || parent_run_id.empty()) return std::nullopt;
        const auto owner_ordinal = layout().find_owner(scope);
        if (!owner_ordinal) return std::nullopt;
        const auto parent = layout().find_run(*owner_ordinal, parent_run_id);
        if (!parent) return std::nullopt;
        return std::make_pair(*owner_ordinal, RelationSubject{*parent});
    }

    [[nodiscard]] RunSegmentContent segment(const RunAt& at, std::uint64_t sequence) const {
        return read_v3_run_segment_with_ref(scoped_layout(), env_, at.run, sequence, at.ref);
    }
    [[nodiscard]] RunSegmentContent head(const RunAt& at) const { return segment(at, at.ref.sequence); }

    // What the head reads hand out: the kept head content when the call may use it, else the projection of the head
    // segment read in full, kept for the next call when the call keeps (memory_v3_codec.h, RunHeadContent).
    [[nodiscard]] std::shared_ptr<const RunHeadContent> head_content(const RunAt& at) const {
        if (std::shared_ptr<const RunHeadContent> kept = find_v3_run_head_content(layout(), env_, at.run, at.ref)) {
            return kept;
        }
        const RunSegmentContent full = head(at);
        if (!layout().has_external_writers() && transition::is_final(full.run().continuation().state)) {
            discard_pending_keeps_for_stream(env_, StreamId{StreamKind::Run, at.run});
            return project_v3_run_head_unkept(full);
        }
        return project_and_keep_v3_run_head(layout(), env_, at.run, at.ref, full);
    }

    // The newest command of the run: the segment the ref names, or the head itself when it is that segment.
    [[nodiscard]] std::optional<ProgramJavaScriptCommandJournalEntry> latest_command(const RunAt& at, const RunHeadContent* head) const {
        if (!at.ref.latest_command_sequence) return std::nullopt;
        const std::uint64_t sequence = *at.ref.latest_command_sequence;
        if (sequence == at.ref.sequence) {
            std::shared_ptr<const RunHeadContent> own;
            if (head == nullptr) {
                own  = head_content(at);
                head = own.get();
            }
            if (!head->holds_publication || !head->last_command) {
                corrupt(CorruptReason::CommandColumn, "the ref's latest command column names a segment without a command");
            }
            return head->last_command;
        }
        const RunSegmentContent content = segment(at, sequence);
        if (!content.publication || content.publication->commands.empty()) {
            corrupt(CorruptReason::CommandColumn, "the ref's latest command column names a segment without a command");
        }
        return content.publication->commands.back();
    }

    // The lease the ref's columns name, with the entry they name.
    [[nodiscard]] std::optional<ProgramExecutionLease> lease(const RunAt& at, const RunHeadContent* head) const {
        if (!at.ref.lease_id) return std::nullopt;
        if (!at.ref.lease_segment_sequence) corrupt(CorruptReason::LeaseColumns, "the ref names a lease without the segment that took it");
        const std::uint64_t sequence = *at.ref.lease_segment_sequence;
        std::optional<ProgramExecutionLease> taken;
        if (sequence == at.ref.sequence) {
            std::shared_ptr<const RunHeadContent> own;
            if (head == nullptr) {
                own  = head_content(at);
                head = own.get();
            }
            taken = head->lease;
        } else {
            taken = segment(at, sequence).lease;
        }
        if (!taken || taken->id() != *at.ref.lease_id) {
            corrupt(CorruptReason::LeaseColumns, "the ref's lease columns name a segment that does not hold the lease");
        }
        return taken;
    }

    // The migration plan of the run: carried by its first publication only (or a re-encoded head archive).
    [[nodiscard]] std::optional<MigrationPlan> migration_plan(const RunAt& at, const RunHeadContent* head) const {
        if (at.ref.from_v2) return std::nullopt;
        if (at.ref.sequence == 1) {
            std::shared_ptr<const RunHeadContent> own;
            if (head == nullptr) {
                own  = head_content(at);
                head = own.get();
            }
            if (!head->holds_publication) corrupt(CorruptReason::MissingEntry, "the first segment of a run holds no publication");
            return head->migration_plan;
        }
        if (head != nullptr && head->is_reencoded_head) {
            return head->migration_plan;
        }
        if (const auto reenc = layout().reencoded_stream_info(StreamId{StreamKind::Run, at.run})) {
            if (reenc->head_sequence != at.ref.sequence) {
                corrupt(CorruptReason::BeyondRef, "the re-encoded run metadata disagrees with the run ref");
            }
            return head != nullptr ? head->migration_plan : head_content(at)->migration_plan;
        }
        const RunSegmentContent first = segment(at, 1);
        if (!first.publication) corrupt(CorruptReason::MissingEntry, "the first segment of a run holds no publication");
        return first.publication->migration_plan;
    }

    // The entries a publication appended to a counted history, in sequence order, after `after`. The run record of every
    // segment counts the entries up to and including that segment; the walk goes from the head back and stops at the
    // first segment whose count is not above `after`. It checks, for the segments it reads, that each one's entries are
    // the ones between the count before it and its own count, and that its count is the one the next segment started from.
    template <typename Entry, typename Count, typename Items, typename Sequence>
    [[nodiscard]] V3Reader::CountedTailResult<Entry> counted_tail(
        const RunAt& at, std::uint64_t after, HistoryReason reason, Count count, Items items, Sequence sequence_of) const {
        const std::uint64_t first_seq     = at.ref.from_v2 ? layout().first_sequence(StreamKind::Run, at.run).value_or(1) : 1;
        bool                reached_first = false;
        const auto check_raw_entries = [&](std::uint64_t sequence,
                                           std::uint64_t counted,
                                           const std::vector<Entry>& entries,
                                           std::optional<std::uint64_t>& newer_before) {
            if (entries.size() > counted) broken(reason, "a segment holds more entries than its run record counts");
            const std::uint64_t before = counted - entries.size();
            for (std::size_t i = 0; i < entries.size(); ++i) {
                if (sequence_of(entries[i]) != before + i + 1) {
                    broken(reason, "a segment's entries are not the ones that follow the count before them");
                }
            }
            if (newer_before && *newer_before != counted) broken(reason, "a segment's count is not the one the next segment starts from");
            if (sequence == first_seq) {
                if (!at.ref.from_v2 && before != 0) broken(reason, "the first segment does not start at the first entry");
                reached_first = true;
            }
            newer_before = before;
            return counted;
        };
        const auto append_tail_chunk = [after, &sequence_of](const std::vector<Entry>& entries,
                                                             std::vector<std::vector<Entry>>& chunks) {
            std::vector<Entry> chunk;
            for (const Entry& entry : entries) {
                if (sequence_of(entry) > after) chunk.push_back(entry);
            }
            chunks.push_back(std::move(chunk));
        };

        std::optional<std::uint64_t> newer_before;
        std::vector<std::vector<Entry>> chunks;  // newest segment first
        const auto handle_reencoded = [&](const RunSegmentContent& content,
                                          std::vector<Entry>       merged) {
            std::sort(merged.begin(), merged.end(), [&](const Entry& lhs, const Entry& rhs) {
                return sequence_of(lhs) < sequence_of(rhs);
            });
            const std::uint64_t counted = count(content.run());
            if (merged.size() != counted) {
                broken(reason, "a re-encoded run head does not hold the full entry range 1..count");
            }
            for (std::size_t i = 0; i < merged.size(); ++i) {
                if (sequence_of(merged[i]) != i + 1) {
                    broken(reason, "a re-encoded run head's entries are not contiguous from 1");
                }
            }
            reached_first = true;
            newer_before  = 0;
            append_tail_chunk(merged, chunks);
        };
        const auto merged_reencoded_items = [&](const RunSegmentContent& content) {
            std::vector<Entry> merged;
            if constexpr (std::is_same_v<Entry, ProgramEvent>) {
                merged.reserve(content.archived_events.size() + items(content).size());
                merged.insert(merged.end(), content.archived_events.begin(), content.archived_events.end());
            } else if constexpr (std::is_same_v<Entry, ProgramEffectOutboxEntry>) {
                merged.reserve(content.archived_effects.size() + items(content).size());
                merged.insert(merged.end(), content.archived_effects.begin(), content.archived_effects.end());
            }
            const std::vector<Entry>& head_items = items(content);
            merged.insert(merged.end(), head_items.begin(), head_items.end());
            return merged;
        };
        if (after > 0 || reason != HistoryReason::EventSequence) {
            walk_v3_run_segments_backward(
                scoped_layout(), env_, at.run, at.ref.sequence, at.ref, [&](const RunSegmentContent& content) -> bool {
                    if (content.is_reencoded_head) {
                        std::vector<Entry> merged = merged_reencoded_items(content);
                        if (merged.size() < count(content.run())) {
                            const auto reenc = layout().reencoded_stream_info(StreamId{StreamKind::Run, at.run});
                            if (reenc && reenc->initial_sequence) {
                                const RunSegmentContent  init_seg   = segment(at, *reenc->initial_sequence);
                                const std::vector<Entry>& init_items = items(init_seg);
                                merged.insert(merged.end(), init_items.begin(), init_items.end());
                            }
                        }
                        handle_reencoded(content, std::move(merged));
                        return false;
                    }
                    const std::vector<Entry>& entries = items(content);
                    const std::uint64_t       counted =
                        check_raw_entries(content.sequence, count(content.run()), entries, newer_before);
                    if (counted <= after) return false;
                    append_tail_chunk(entries, chunks);
                    return true;
                });
        } else {
            struct CompactSegmentEntries {
                std::uint64_t      sequence          = 0;
                std::uint64_t      counted           = 0;
                bool               is_reencoded_head = false;
                std::vector<Entry> entries;
                std::vector<Entry> merged_reencoded;
            };
            std::vector<CompactSegmentEntries> segments;
            replay_v3_run_stream_each(scoped_layout(), env_, at.run, [&](const RunSegmentContent& content) {
                if (content.is_reencoded_head) {
                    segments.push_back(CompactSegmentEntries{
                        content.sequence, count(content.run()), true, {}, merged_reencoded_items(content)});
                } else {
                    segments.push_back(CompactSegmentEntries{
                        content.sequence, count(content.run()), false, items(content), {}});
                }
            });
            for (auto it = segments.rbegin(); it != segments.rend(); ++it) {
                if (it->is_reencoded_head) {
                    if (it->merged_reencoded.size() < it->counted && segments.size() >= 2) {
                        const auto reenc = layout().reencoded_stream_info(StreamId{StreamKind::Run, at.run});
                        if (reenc && reenc->initial_sequence &&
                            segments.front().sequence == *reenc->initial_sequence) {
                            it->merged_reencoded.insert(it->merged_reencoded.end(), segments.front().entries.begin(),
                                                        segments.front().entries.end());
                        }
                    }
                    std::sort(it->merged_reencoded.begin(), it->merged_reencoded.end(),
                              [&](const Entry& lhs, const Entry& rhs) { return sequence_of(lhs) < sequence_of(rhs); });
                    if (it->merged_reencoded.size() != it->counted) {
                        broken(reason, "a re-encoded run head does not hold the full entry range 1..count");
                    }
                    for (std::size_t i = 0; i < it->merged_reencoded.size(); ++i) {
                        if (sequence_of(it->merged_reencoded[i]) != i + 1) {
                            broken(reason, "a re-encoded run head's entries are not contiguous from 1");
                        }
                    }
                    reached_first = true;
                    newer_before  = 0;
                    append_tail_chunk(it->merged_reencoded, chunks);
                    break;
                }
                const std::uint64_t counted =
                    check_raw_entries(it->sequence, it->counted, it->entries, newer_before);
                if (counted <= after) break;
                append_tail_chunk(it->entries, chunks);
            }
        }
        V3Reader::CountedTailResult<Entry> out;
        for (auto chunk = chunks.rbegin(); chunk != chunks.rend(); ++chunk) {
            out.entries.insert(out.entries.end(), std::make_move_iterator(chunk->begin()), std::make_move_iterator(chunk->end()));
        }
        out.earliest_before  = newer_before;
        out.reached_first_v3 = reached_first;
        return out;
    }

    // The histories folded over the whole run stream, as the current store keeps them: the context publications in append
    // order, the synthesis records one per proposal at the position of the first appearance, the hook heads in
    // invocation-id order, and the commands in append order. Only the histories `needs` names are built.
    [[nodiscard]] Histories histories(const RunAt& at, const HistoryNeeds& needs) const {
        Histories out;
        transition::HookHeadFold hooks;
        replay_v3_run_stream_each(scoped_layout(), env_, at.run, [&](const RunSegmentContent& segment_content) {
            if (segment_content.is_reencoded_head) {
                out.contexts.clear();
                out.syntheses.clear();
                out.invalid_hook_invocations.clear();
                hooks = transition::HookHeadFold{};
            }
            if (!segment_content.publication) return;
            const ProgramTransitionPublication& pub = *segment_content.publication;
            if (needs.contexts) {
                if (segment_content.is_reencoded_head) {
                    out.contexts.insert(out.contexts.end(), segment_content.archived_context_publications.begin(),
                                        segment_content.archived_context_publications.end());
                }
                if (pub.context_publication) out.contexts.push_back(*pub.context_publication);
            }
            if (needs.hooks) {
                if (segment_content.is_reencoded_head) {
                    const ProgramRunRecord& seg_run = segment_content.run();
                    for (const HookOutboxEntry& entry : segment_content.archived_hook_outbox_entries) {
                        if (needs.check_hook_transitions) {
                            bool ok = true;
                            try {
                                ok = hooks.append_checked(entry, seg_run);
                            } catch (const std::invalid_argument&) {
                                ok = false;
                            }
                            if (!ok) {
                                out.invalid_hook_invocations.emplace(entry.data().invocation.id());
                                hooks.append(entry);
                            }
                        } else {
                            hooks.append(entry);
                        }
                    }
                }
                if (needs.check_hook_transitions) {
                    std::set<std::string_view> seg_seen;
                    const ProgramRunRecord&    seg_run = segment_content.run();
                    for (const HookOutboxEntry& entry : pub.hook_outbox_entries) {
                        const std::string_view inv_id = entry.data().invocation.id();
                        bool                   ok     = seg_seen.emplace(inv_id).second;
                        if (ok) {
                            try {
                                ok = hooks.append_checked(entry, seg_run);
                            } catch (const std::invalid_argument&) {
                                ok = false;
                            }
                        }
                        if (!ok) {
                            out.invalid_hook_invocations.emplace(inv_id);
                            hooks.append(entry);
                        }
                    }
                } else {
                    for (const HookOutboxEntry& entry : pub.hook_outbox_entries) hooks.append(entry);
                }
            }
            if (needs.syntheses) {
                auto fold_synthesis = [&](const ProgramChildSynthesisRecord& record) {
                    const auto found = std::find_if(out.syntheses.begin(), out.syntheses.end(),
                                                    [&](const ProgramChildSynthesisRecord& old) {
                                                        return old.data().proposal.id() == record.data().proposal.id();
                                                    });
                    if (found == out.syntheses.end()) {
                        out.syntheses.push_back(record);
                    } else {
                        *found = record;
                    }
                };
                if (segment_content.is_reencoded_head) {
                    for (const ProgramChildSynthesisRecord& record : segment_content.archived_child_synthesis_records) {
                        fold_synthesis(record);
                    }
                }
                for (const ProgramChildSynthesisRecord& record : pub.child_synthesis_records) {
                    fold_synthesis(record);
                }
            }
            if (needs.commands) {
                if (segment_content.is_reencoded_head) {
                    out.commands.insert(out.commands.end(), segment_content.archived_commands.begin(),
                                        segment_content.archived_commands.end());
                }
                out.commands.insert(out.commands.end(), pub.commands.begin(), pub.commands.end());
                if (segment_content.is_reencoded_head) {
                    std::sort(out.commands.begin(), out.commands.end(),
                              [](const ProgramJavaScriptCommandJournalEntry& lhs,
                                 const ProgramJavaScriptCommandJournalEntry& rhs) {
                                  return lhs.sequence() < rhs.sequence();
                              });
                }
            }
        });
        if (needs.hooks) out.hooks = std::move(hooks).heads();
        return out;
    }

    // The context publications after epoch `after`, found by a walk back from the head that stops at the newest epoch that
    // is not after it. That epoch is returned too: the first of the others has to follow it.
    [[nodiscard]] V3Reader::ContextTail context_tail(const RunAt& at, std::uint64_t after) const {
        V3Reader::ContextTail                  out;
        std::vector<ProgramContextPublication> newest_first;
        walk_v3_run_segments_backward(
            scoped_layout(), env_, at.run, at.ref.sequence, at.ref, [&](const RunSegmentContent& content) -> bool {
                if (content.is_reencoded_head) {
                    std::vector<ProgramContextPublication> merged = content.archived_context_publications;
                    if (content.publication && content.publication->context_publication) {
                        merged.push_back(*content.publication->context_publication);
                    }
                    std::sort(merged.begin(), merged.end(),
                              [](const ProgramContextPublication& lhs, const ProgramContextPublication& rhs) {
                                  return lhs.epoch.sequence() < rhs.epoch.sequence();
                              });
                    for (auto it = merged.rbegin(); it != merged.rend(); ++it) {
                        if (it->epoch.sequence() > after) {
                            newest_first.push_back(*it);
                        } else {
                            out.before = *it;
                            break;
                        }
                    }
                    return false;
                }
                if (!content.publication || !content.publication->context_publication) return true;
                const ProgramContextPublication& context = *content.publication->context_publication;
                if (context.epoch.sequence() > after) {
                    newest_first.push_back(context);
                    return true;
                }
                out.before = context;
                return false;
            });
        out.publications.assign(std::make_move_iterator(newest_first.rbegin()),
                                std::make_move_iterator(newest_first.rend()));
        return out;
    }

private:
    void ensure_scope() const {
        if (!scope_) {
            scope_.emplace(layout_);
        }
    }

    const V3CodecEnv&                env_;
    const V3LayoutSource&            layout_;
    mutable std::optional<V3LayoutReadScope> scope_;
};

template <typename Fn>
auto with_access(const V3CodecEnv& env, const V3LayoutSource& layout, Fn&& fn) {
    const Access access(env, layout);
    if constexpr (std::is_void_v<std::invoke_result_t<Fn&, const Access&>>) {
        fn(access);
        access.finish();
        return;
    } else {
        auto result = fn(access);
        access.finish();
        return result;
    }
}

// The read's keeps are staged outside and committed after the layout's read scope has finished: the scope pins the
// layout's snapshot while the segments are read, and the keep batch commits after the last check of the call.
template <typename Fn>
decltype(auto) with_verified_keeps(const V3CodecEnv& env, Fn&& fn) {
    V3ReadKeepScope keep_scope(env);
    if constexpr (std::is_void_v<std::invoke_result_t<Fn&&, const V3CodecEnv&>>) {
        std::forward<Fn>(fn)(keep_scope.env());
        keep_scope.commit();
        return;
    } else {
        decltype(auto) result = std::forward<Fn>(fn)(keep_scope.env());
        keep_scope.commit();
        return result;
    }
}

const std::vector<ProgramEvent>& no_events() {
    static const std::vector<ProgramEvent> none;
    return none;
}
const std::vector<ProgramEffectOutboxEntry>& no_effects() {
    static const std::vector<ProgramEffectOutboxEntry> none;
    return none;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------------
// The storage.
// ---------------------------------------------------------------------------------------------------------------------

MemoryV3Storage::MemoryV3Storage(const record_v3::Configuration& configuration, LayoutOptions layout_options,
                                 KeptScopeOptions scopes)
    : codec_(std::make_unique<MemoryV3Codec>(configuration, scopes)),
      layout_(std::make_unique<MemoryV3Layout>(layout_options)) {}
MemoryV3Storage::~MemoryV3Storage() = default;
const MemoryV3Codec&  MemoryV3Storage::codec() const noexcept { return *codec_; }
MemoryV3Layout&       MemoryV3Storage::layout() noexcept { return *layout_; }
const MemoryV3Layout& MemoryV3Storage::layout() const noexcept { return *layout_; }

// ---------------------------------------------------------------------------------------------------------------------
// The public reads.
// ---------------------------------------------------------------------------------------------------------------------

std::optional<ProgramRunPublicationHead> V3Reader::run_publication_head(std::string_view owner, std::string_view run_id) const {
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> std::optional<ProgramRunPublicationHead> {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> std::optional<ProgramRunPublicationHead> {
            const auto   at = access.run(owner, run_id);
            if (!at) return std::nullopt;
            const std::shared_ptr<const RunHeadContent> head = access.head_content(*at);
            validate_run_publication_head(head->run_record, head->journal_record, owner, run_id);
            return ProgramRunPublicationHead{head->run_record, head->journal_record};
        });
    });
}

std::optional<ProgramCommandPublicationHead> V3Reader::command_publication_head(std::string_view owner, std::string_view run_id) const {
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> std::optional<ProgramCommandPublicationHead> {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> std::optional<ProgramCommandPublicationHead> {
            const auto   at = access.run(owner, run_id);
            if (!at) return std::nullopt;
            const std::shared_ptr<const RunHeadContent> head = access.head_content(*at);
            ProgramCommandPublicationHead out{head->run_record, head->journal_record, access.latest_command(*at, head.get())};
            validate_command_publication_head(out, owner, run_id);
            return out;
        });
    });
}

std::optional<ProgramRunRecord> V3Reader::run(std::string_view owner, std::string_view run_id) const {
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> std::optional<ProgramRunRecord> {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> std::optional<ProgramRunRecord> {
            const auto   at = access.run(owner, run_id);
            if (!at) return std::nullopt;
            return access.head_content(*at)->run_record;
        });
    });
}

std::optional<ProgramJournalRecord> V3Reader::latest(std::string_view owner, std::string_view run_id) const {
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> std::optional<ProgramJournalRecord> {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> std::optional<ProgramJournalRecord> {
            const auto   at = access.run(owner, run_id);
            if (!at) return std::nullopt;
            return access.head_content(*at)->journal_record;
        });
    });
}

std::vector<ProgramEvent> V3Reader::events(std::string_view owner, std::string_view run_id, std::uint64_t after) const {
    return events_with_boundary(owner, run_id, after).entries;
}

V3Reader::CountedTailResult<ProgramEvent> V3Reader::events_with_boundary(
    std::string_view owner, std::string_view run_id, std::uint64_t after) const {
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> CountedTailResult<ProgramEvent> {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> CountedTailResult<ProgramEvent> {
            const auto at = access.run(owner, run_id);
            if (!at) return {};
            return access.counted_tail<ProgramEvent>(
                *at, after, HistoryReason::EventSequence, [](const ProgramRunRecord& run) { return run.event_sequence(); },
                [](const RunSegmentContent& content) -> const std::vector<ProgramEvent>& {
                    return content.publication ? content.publication->events : no_events();
                },
                [](const ProgramEvent& event) { return event.sequence; });
        });
    });
}

std::vector<ProgramEffectOutboxEntry> V3Reader::effects(std::string_view owner, std::string_view run_id, std::uint64_t after) const {
    return effects_with_boundary(owner, run_id, after).entries;
}

V3Reader::CountedTailResult<ProgramEffectOutboxEntry> V3Reader::effects_with_boundary(
    std::string_view owner, std::string_view run_id, std::uint64_t after) const {
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> CountedTailResult<ProgramEffectOutboxEntry> {
        return with_access(scoped_env, *layout_,
                           [&](const Access& access) -> CountedTailResult<ProgramEffectOutboxEntry> {
            const auto at = access.run(owner, run_id);
            if (!at) return {};
            return access.counted_tail<ProgramEffectOutboxEntry>(
                *at, after, HistoryReason::EffectSequence, [](const ProgramRunRecord& run) { return run.effect_sequence(); },
                [](const RunSegmentContent& content) -> const std::vector<ProgramEffectOutboxEntry>& {
                    return content.publication ? content.publication->effects : no_effects();
                },
                [](const ProgramEffectOutboxEntry& effect) { return effect.sequence(); });
        });
    });
}

std::vector<ProgramJavaScriptCommandJournalEntry> V3Reader::javascript_commands(std::string_view owner, std::string_view run_id,
                                                                                std::uint64_t after) const {
    return javascript_commands_with_boundary(owner, run_id, after).commands;
}

V3Reader::CommandTailResult V3Reader::javascript_commands_with_boundary(
    std::string_view owner, std::string_view run_id, std::uint64_t after) const {
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> CommandTailResult {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> CommandTailResult {
            const auto at = access.run(owner, run_id);
            if (!at) return {};
            if (!at->ref.latest_command_sequence) return CommandTailResult{{}, std::nullopt, true};
            const std::uint64_t latest_seq = *at->ref.latest_command_sequence;

            const auto extract_segment =
                [after](const RunSegmentContent& content, std::optional<std::uint64_t>& newer_first,
                        std::vector<std::vector<ProgramJavaScriptCommandJournalEntry>>& chunks) -> bool {
                if (!content.publication || content.publication->commands.empty()) return false;
                const auto& commands = content.publication->commands;
                for (std::size_t i = 0; i < commands.size(); ++i) {
                    if (commands[i].sequence() != commands.front().sequence() + i) {
                        broken(HistoryReason::CommandSequence, "a segment's commands are not consecutive");
                    }
                }
                if (newer_first && *newer_first != commands.back().sequence() + 1) {
                    broken(HistoryReason::CommandSequence, "a segment's commands do not continue the commands before them");
                }
                newer_first = commands.front().sequence();
                std::vector<ProgramJavaScriptCommandJournalEntry> chunk;
                for (const auto& command : commands) {
                    if (command.sequence() > after) chunk.push_back(command);
                }
                chunks.push_back(std::move(chunk));
                return commands.front().sequence() <= after;
            };

            std::vector<std::vector<ProgramJavaScriptCommandJournalEntry>> chunks;  // newest segment first
            std::optional<std::uint64_t>                                   newer_first;
            bool                                                           stopped_at_after = false;
            walk_v3_run_segments_backward(
                access.scoped_layout(), access.env(), at->run, latest_seq, at->ref,
                [&](const RunSegmentContent& content) -> bool {
                    if (content.is_reencoded_head) {
                        std::vector<ProgramJavaScriptCommandJournalEntry> merged = content.archived_commands;
                        if (content.publication) {
                            merged.insert(merged.end(), content.publication->commands.begin(),
                                          content.publication->commands.end());
                        }
                        const auto reenc = access.layout().reencoded_stream_info(StreamId{StreamKind::Run, at->run});
                        if (reenc && reenc->initial_sequence) {
                            const RunSegmentContent init_seg = access.segment(*at, *reenc->initial_sequence);
                            if (init_seg.publication) {
                                merged.insert(merged.end(), init_seg.publication->commands.begin(),
                                              init_seg.publication->commands.end());
                            }
                        }
                        if (merged.empty()) return false;
                        std::sort(merged.begin(), merged.end(),
                                  [](const ProgramJavaScriptCommandJournalEntry& lhs,
                                     const ProgramJavaScriptCommandJournalEntry& rhs) {
                                      return lhs.sequence() < rhs.sequence();
                                  });
                        for (std::size_t i = 0; i < merged.size(); ++i) {
                            if (merged[i].sequence() != merged.front().sequence() + i) {
                                broken(HistoryReason::CommandSequence,
                                       "a re-encoded head's commands are not consecutive");
                            }
                        }
                        newer_first = merged.front().sequence();
                        std::vector<ProgramJavaScriptCommandJournalEntry> chunk;
                        for (const auto& command : merged) {
                            if (command.sequence() > after) chunk.push_back(command);
                        }
                        chunks.push_back(std::move(chunk));
                        stopped_at_after = (merged.front().sequence() <= after);
                        return false;
                    }
                    if (extract_segment(content, newer_first, chunks)) {
                        stopped_at_after = true;
                        return false;
                    }
                    return true;
                });
            CommandTailResult out;
            out.earliest_sequence = newer_first;
            out.reached_first_v3  = !stopped_at_after;
            for (auto chunk = chunks.rbegin(); chunk != chunks.rend(); ++chunk) {
                out.commands.insert(out.commands.end(), std::make_move_iterator(chunk->begin()),
                                    std::make_move_iterator(chunk->end()));
            }
            return out;
        });
    });
}

std::optional<ProgramRunRecord> V3Reader::splice_seeded_histories(
    std::string_view                                   owner,
    std::string_view                                   run_id,
    const ProgramJournalRecord&                        v2_head_journal,
    bool                                               check_hook_transitions,
    std::vector<ProgramContextPublication>&            contexts,
    std::vector<ProgramChildSynthesisRecord>&          syntheses,
    transition::HookHeadFold&                          hooks,
    std::vector<ProgramJavaScriptCommandJournalEntry>& commands,
    std::set<std::string, std::less<>>&                invalid_hook_invocations) const {
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> std::optional<ProgramRunRecord> {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> std::optional<ProgramRunRecord> {
            const auto at = access.run(owner, run_id);
            if (!at) return std::nullopt;
            std::optional<ProgramRunRecord> head_run;
            bool                            seen_first = false;
            replay_v3_run_stream_each(
                access.scoped_layout(), access.env(), at->run, [&](const RunSegmentContent& segment_content) {
                    const ProgramJournalRecord& journal = segment_content.journal();
                    if (!seen_first) {
                        if (journal.previous_id != v2_head_journal.id) {
                            corrupt(CorruptReason::JournalChain,
                                    "first v3 journal record does not name the v2 head journal");
                        }
                        if (journal.sequence != v2_head_journal.sequence + 1) {
                            corrupt(CorruptReason::JournalSequence,
                                    "first v3 journal record sequence does not follow the v2 head");
                        }
                        if (journal.continuation.fence < v2_head_journal.continuation.fence) {
                            corrupt(CorruptReason::FenceDecreased,
                                    "fence decreased across the v2 to v3 seam");
                        }
                        seen_first = true;
                    }
                    head_run = segment_content.run();
                    if (!segment_content.publication) return;
                    const ProgramTransitionPublication& pub = *segment_content.publication;
                    if (pub.context_publication) contexts.push_back(*pub.context_publication);
                    if (check_hook_transitions) {
                        std::set<std::string_view> seg_seen;
                        for (const HookOutboxEntry& entry : pub.hook_outbox_entries) {
                            const std::string_view inv_id = entry.data().invocation.id();
                            bool                   ok     = seg_seen.emplace(inv_id).second;
                            if (ok) {
                                try {
                                    ok = hooks.append_checked(entry, *head_run);
                                } catch (const std::invalid_argument&) {
                                    ok = false;
                                }
                            }
                            if (!ok) {
                                invalid_hook_invocations.emplace(inv_id);
                                hooks.append(entry);
                            }
                        }
                    } else {
                        for (const HookOutboxEntry& entry : pub.hook_outbox_entries) hooks.append(entry);
                    }
                    for (const ProgramChildSynthesisRecord& record : pub.child_synthesis_records) {
                        const auto found = std::find_if(
                            syntheses.begin(), syntheses.end(), [&](const ProgramChildSynthesisRecord& old) {
                                return old.data().proposal.id() == record.data().proposal.id();
                            });
                        if (found == syntheses.end()) {
                            syntheses.push_back(record);
                        } else {
                            *found = record;
                        }
                    }
                    for (const auto& cmd : pub.commands) {
                        const std::uint64_t expected_seq = commands.empty() ? 1 : commands.back().sequence() + 1;
                        if (cmd.sequence() != expected_seq) {
                            broken(HistoryReason::CommandSequence,
                                   "seeded v3 commands do not continue the prior command sequence");
                        }
                        commands.push_back(cmd);
                    }
                });
            return head_run;
        });
    });
}

std::vector<ProgramContextPublication> V3Reader::context_publications(std::string_view owner, std::string_view run_id,
                                                                      std::uint64_t after) const {
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> std::vector<ProgramContextPublication> {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> std::vector<ProgramContextPublication> {
            const auto   at = access.run(owner, run_id);
            if (!at) return {};
            if (after > 0) return access.context_tail(*at, after).publications;
            return access.histories(*at, HistoryNeeds{.contexts = true}).contexts;
        });
    });
}

V3Reader::ContextTail V3Reader::context_publications_tail(std::string_view owner, std::string_view run_id,
                                                          std::uint64_t after) const {
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> ContextTail {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> ContextTail {
            const auto   at = access.run(owner, run_id);
            if (!at) return {};
            return access.context_tail(*at, after);
        });
    });
}

std::vector<ProgramChildSynthesisRecord> V3Reader::child_syntheses(std::string_view owner, std::string_view run_id) const {
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> std::vector<ProgramChildSynthesisRecord> {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> std::vector<ProgramChildSynthesisRecord> {
            const auto   at = access.run(owner, run_id);
            if (!at) return {};
            return access.histories(*at, HistoryNeeds{.syntheses = true}).syntheses;
        });
    });
}

std::vector<HookOutboxEntry> V3Reader::hook_outbox_entries(std::string_view owner, std::string_view run_id) const {
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> std::vector<HookOutboxEntry> {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> std::vector<HookOutboxEntry> {
            const auto   at = access.run(owner, run_id);
            if (!at) return {};
            return access.histories(*at, HistoryNeeds{.hooks = true}).hooks;
        });
    });
}

std::optional<V3Reader::VerifiedHistory> V3Reader::histories_with_head(std::string_view owner,
                                                                       std::string_view run_id) const {
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> std::optional<VerifiedHistory> {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> std::optional<VerifiedHistory> {
            const auto   at = access.run(owner, run_id);
            if (!at) return std::nullopt;
            std::vector<ProgramContextPublication> contexts;
            transition::HookHeadFold               hooks;
            std::optional<ProgramRunRecord>        head_run;
            replay_v3_run_stream_each(access.scoped_layout(), access.env(), at->run, [&](const RunSegmentContent& segment_content) {
                if (segment_content.is_reencoded_head) {
                    contexts.clear();
                    hooks = transition::HookHeadFold{};
                }
                head_run = segment_content.run();
                if (!segment_content.publication) return;
                const ProgramTransitionPublication& pub = *segment_content.publication;
                if (segment_content.is_reencoded_head) {
                    contexts.insert(contexts.end(), segment_content.archived_context_publications.begin(),
                                    segment_content.archived_context_publications.end());
                    for (const HookOutboxEntry& entry : segment_content.archived_hook_outbox_entries) hooks.append(entry);
                }
                if (pub.context_publication) contexts.push_back(*pub.context_publication);
                for (const HookOutboxEntry& entry : pub.hook_outbox_entries) hooks.append(entry);
            });
            if (!head_run) return std::nullopt;
            return VerifiedHistory{std::move(contexts), std::move(hooks).heads(), std::move(*head_run)};
        });
    });
}

std::optional<MigrationPlan> V3Reader::migration_plan(std::string_view owner, std::string_view run_id) const {
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> std::optional<MigrationPlan> {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> std::optional<MigrationPlan> {
            const auto   at = access.run(owner, run_id);
            if (!at) return std::nullopt;
            return access.migration_plan(*at, nullptr);
        });
    });
}

std::optional<ProgramRunLineage> read_v3_lineage_head_cached(
    const Access& access, std::uint64_t lineage_ordinal, const LineageRef& ref) {
    if (const std::shared_ptr<const LineageHeadContent> kept =
            find_v3_lineage_head_content(access.layout(), access.env(), lineage_ordinal, ref)) {
        return kept->head;
    }
    LineageSegmentContent content = read_v3_lineage_segment_with_ref(
        access.scoped_layout(), access.env(), lineage_ordinal, ref.sequence, ref);
    if (content.head) {
        (void)project_and_keep_v3_lineage_head(access.layout(), access.env(), lineage_ordinal, ref, *content.head);
    }
    return std::move(content.head);
}

std::optional<ProgramRunLineage> V3Reader::lineage(std::string_view owner, std::string_view lineage_id) const {
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> std::optional<ProgramRunLineage> {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> std::optional<ProgramRunLineage> {
            const auto   found = access.lineage(owner, lineage_id);
            if (!found) return std::nullopt;
            return read_v3_lineage_head_cached(access, found->first, found->second);
        });
    });
}

std::optional<ProgramRunLineage> V3Reader::run_lineage(std::string_view owner, std::string_view run_id) const {
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> std::optional<ProgramRunLineage> {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> std::optional<ProgramRunLineage> {
            const auto   at = access.run(owner, run_id);
            if (!at) return std::nullopt;
            const auto ordinal = access.layout().run_lineage(at->run);
            if (!ordinal) return std::nullopt;
            const auto ref = access.layout().lineage_ref(*ordinal);
            if (!ref) corrupt(CorruptReason::NoTableRow, "the run names a lineage the layout holds no ref for");
            return read_v3_lineage_head_cached(access, *ordinal, *ref);
        });
    });
}

std::optional<ProgramRunLineage> V3Reader::lineage_head(std::string_view owner, std::string_view lineage_id,
                                                        std::string_view head_id) const {
    if (head_id.empty()) return std::nullopt;
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> std::optional<ProgramRunLineage> {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> std::optional<ProgramRunLineage> {
            const auto   found = access.lineage(owner, lineage_id);
            if (!found) return std::nullopt;
            if (found->second.head_id == head_id) {
                return read_v3_lineage_head_cached(access, found->first, found->second);
            }
            std::optional<ProgramRunLineage> matched;
            walk_v3_lineage_segments_backward(
                access.scoped_layout(), access.env(), found->first, found->second.sequence, found->second,
                [&](LineageSegmentContent content) -> bool {
                    if (content.head && content.head->id() == head_id) {
                        matched = std::move(content.head);
                        return false;
                    }
                    return true;
                });
            return matched;
        });
    });
}

std::optional<ProgramRunGeneration> V3Reader::generation(std::string_view owner, std::string_view lineage_id,
                                                         std::uint64_t generation) const {
    if (generation == 0) return std::nullopt;
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> std::optional<ProgramRunGeneration> {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> std::optional<ProgramRunGeneration> {
            const auto   found = access.lineage(owner, lineage_id);
            if (!found) return std::nullopt;
            const auto owner_ordinal = access.layout().lineage_owner(found->first);
            if (!owner_ordinal) return std::nullopt;
            const auto locator = access.layout().generation(*owner_ordinal, found->first, generation);
            if (!locator) return std::nullopt;
            if (const std::shared_ptr<const ProgramRunGeneration> kept = find_v3_generation_content(
                    access.layout(), access.env(), found->first, found->second, generation,
                    locator->lineage_segment_sequence)) {
                return *kept;
            }
            auto content = read_v3_lineage_segment_with_ref(access.scoped_layout(), access.env(), found->first,
                                                            locator->lineage_segment_sequence, found->second);
            if (!content.generation) corrupt(CorruptReason::GenerationRow, "the generation index row names a lineage segment without the generation");
            return std::move(content.generation);
        });
    });
}

std::optional<ProgramTransitionPublication> V3Reader::generation_initial_publication(std::string_view owner,
                                                                                     std::string_view lineage_id,
                                                                                     std::uint64_t generation) const {
    if (generation == 0) return std::nullopt;
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> std::optional<ProgramTransitionPublication> {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> std::optional<ProgramTransitionPublication> {
            const auto   found = access.lineage(owner, lineage_id);
            if (!found) return std::nullopt;
            const auto owner_ordinal = access.layout().lineage_owner(found->first);
            if (!owner_ordinal) return std::nullopt;
            auto content = read_v3_generation_initial(access.scoped_layout(), access.env(), *owner_ordinal, found->first, generation);
            if (!content) return std::nullopt;
            return std::move(content->publication);
        });
    });
}

std::optional<GraphMigrationCapsule> V3Reader::graph_migration_capsule(std::string_view owner, std::string_view run_id,
                                                                       std::string_view source_lineage_head_id) const {
    if (source_lineage_head_id.empty()) return std::nullopt;
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> std::optional<GraphMigrationCapsule> {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> std::optional<GraphMigrationCapsule> {
            const auto   owner_ordinal = access.owner(owner);
            if (!owner_ordinal || run_id.empty()) return std::nullopt;
            const auto run_ordinal = access.layout().find_run(*owner_ordinal, run_id);
            if (!run_ordinal) return std::nullopt;
            auto content = read_v3_by_capsule(access.scoped_layout(), access.env(), *owner_ordinal, *run_ordinal, source_lineage_head_id);
            if (!content) return std::nullopt;
            return std::move(content->capsule);
        });
    });
}

std::optional<ProgramExecutionLease> V3Reader::execution_lease(std::string_view owner, std::string_view run_id) const {
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> std::optional<ProgramExecutionLease> {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> std::optional<ProgramExecutionLease> {
            const auto   at = access.run(owner, run_id);
            if (!at) return std::nullopt;
            return access.lease(*at, nullptr);
        });
    });
}

std::optional<ProgramChildRelationHead> V3Reader::child_relation_head(std::string_view owner, std::string_view parent_run_id) const {
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> std::optional<ProgramChildRelationHead> {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> std::optional<ProgramChildRelationHead> {
            const auto   set = access.relation_set(owner, parent_run_id);
            if (!set) return std::nullopt;
            const auto ref = access.layout().relation_ref(set->second);
            if (!ref) return std::nullopt;
            // The kept head record when the call may use it, else the head segment read in full, kept for the next call
            // when the call keeps (memory_v3_codec.h, RelationHeadContent).
            if (const std::shared_ptr<const RelationHeadContent> kept =
                    find_v3_relation_head_content(access.layout(), access.env(), set->second, *ref)) {
                return kept->head;
            }
            RelationSegmentContent content =
                read_v3_relation_segment_with_ref(access.scoped_layout(), access.env(), set->second, ref->sequence, ref);
            (void)project_and_keep_v3_relation_head(access.layout(), access.env(), set->second, *ref, *content.head);
            return std::move(content.head);
        });
    });
}

std::optional<ProgramChildRelation> V3Reader::child_relation(std::string_view owner, std::string_view parent_run_id,
                                                             std::string_view child_run_id) const {
    if (child_run_id.empty()) return std::nullopt;
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> std::optional<ProgramChildRelation> {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> std::optional<ProgramChildRelation> {
            const auto   set = access.relation_set(owner, parent_run_id);
            if (!set) return std::nullopt;
            const auto child = access.layout().find_run(set->first, child_run_id);
            if (!child) return std::nullopt;
            std::optional<RelationRef> ref;
            if (access.env().keep_head_content && !access.layout().has_external_writers()) {
                ref = access.layout().relation_ref(set->second);
                if (ref) {
                    const auto seq = access.layout().child_segment(set->first, set->second, *child);
                    if (!seq) return std::nullopt;
                    if (const auto kept = find_v3_child_relation_content(
                            access.layout(), access.env(), set->second, *ref, *child, *seq)) {
                        return *kept;
                    }
                }
            }
            auto content = read_v3_by_child(access.scoped_layout(), access.env(), set->first, set->second, *child);
            if (!content) return std::nullopt;
            if (ref && content->rows.empty() && content->row.has_value()) {
                keep_v3_child_relation_content(access.layout(), access.env(), set->second, *ref, *child,
                                               content->sequence, *content->row);
            }
            return std::move(content->row);
        });
    });
}

std::vector<ProgramChildRelation> V3Reader::child_relations(std::string_view owner, std::string_view parent_run_id,
                                                            bool open_only) const {
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> std::vector<ProgramChildRelation> {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> std::vector<ProgramChildRelation> {
            std::vector<ProgramChildRelation> rows;
            const auto                        set = access.relation_set(owner, parent_run_id);
            if (!set) return rows;
            const auto children = access.layout().children_of(set->first, set->second);
            if (children.empty()) return rows;
            std::optional<RelationRef> ref;
            if (access.env().keep_head_content && !access.layout().has_external_writers()) {
                ref = access.layout().relation_ref(set->second);
                if (ref) {
                    std::vector<ProgramChildRelation> cached_rows;
                    cached_rows.reserve(children.size());
                    bool all_hit = true;
                    for (const auto& [child, sequence] : children) {
                        const auto kept = find_v3_child_relation_content(
                            access.layout(), access.env(), set->second, *ref, child, sequence);
                        if (!kept) {
                            all_hit = false;
                            break;
                        }
                        if (!open_only || kept->is_open()) cached_rows.push_back(*kept);
                    }
                    if (all_hit) {
                        std::sort(cached_rows.begin(), cached_rows.end(),
                                  [](const ProgramChildRelation& lhs, const ProgramChildRelation& rhs) {
                                      return lhs.ordinal() < rhs.ordinal();
                                  });
                        return cached_rows;
                    }
                }
            }
            std::size_t matched_child_rows = 0;
            auto        push_row           = [&](const RelationSegmentContent& content) {
                if (!content.rows.empty()) {
                    for (const ProgramChildRelation& r : content.rows) {
                        ++matched_child_rows;
                        if (!open_only || r.is_open()) rows.push_back(r);
                    }
                    return;
                }
                if (!content.row) corrupt(CorruptReason::ChildColumn, "the child index names a relation segment without a row");
                ++matched_child_rows;
                if (ref) {
                    if (const auto child_ord = access.layout().find_run(set->first, content.row->child_run_id())) {
                        keep_v3_child_relation_content(access.layout(), access.env(), set->second, *ref, *child_ord,
                                                       content.sequence, *content.row);
                    }
                }
                if (!open_only || content.row->is_open()) rows.push_back(*content.row);
            };
            if (children.size() == 1) {
                const auto content =
                    read_v3_relation_segment(access.scoped_layout(), access.env(), set->second, children.front().second);
                push_row(content);
            } else {
                std::vector<std::uint64_t> sequences;
                sequences.reserve(children.size());
                for (const auto& [child, sequence] : children) {
                    (void)child;
                    sequences.push_back(sequence);
                }
                std::sort(sequences.begin(), sequences.end());
                sequences.erase(std::unique(sequences.begin(), sequences.end()), sequences.end());
                for (const auto& content :
                     read_v3_relation_segments(access.scoped_layout(), access.env(), set->second, sequences)) {
                    push_row(content);
                }
            }
            if (matched_child_rows < children.size()) {
                corrupt(CorruptReason::ChildRow, "the child index names a relation segment that does not hold every child");
            }
            std::sort(rows.begin(), rows.end(), [](const ProgramChildRelation& lhs, const ProgramChildRelation& rhs) {
                return lhs.ordinal() < rhs.ordinal();
            });
            return rows;
        });
    });
}

bool V3Reader::writer_is_stale(std::string_view owner, std::string_view run_id, std::uint64_t expected_fence) const {
    return with_access(env_, *layout_, [&](const Access& access) -> bool {
        const auto at = access.run(owner, run_id);
        return at && transition::writer_fence_is_below_stored(expected_fence, at->ref.fence);
    });
}

std::optional<CurrentRun> V3Reader::current_run(std::string_view owner, std::string_view run_id, std::string_view request_journal_id,
                                                bool with_migration_plan) const {
    return with_verified_keeps(env_, [&](const V3CodecEnv& scoped_env) -> std::optional<CurrentRun> {
        return with_access(scoped_env, *layout_, [&](const Access& access) -> std::optional<CurrentRun> {
            const auto   at = access.run(owner, run_id);
            if (!at) return std::nullopt;
            // The head's publication bytes serve the validator's compare of an exact retry; they are rebuilt only for a request
            // that names the head's journal record, which reads the head segment in full (a kept head content holds no text).
            // A takeover's head segment holds none.
            std::optional<RunSegmentContent>      full;
            std::shared_ptr<const RunHeadContent> head;
            if (request_journal_id == at->ref.head_id) {
                full.emplace(access.head(*at));
                head = project_and_keep_v3_run_head(access.layout(), access.env(), at->run, at->ref, *full);
            } else {
                head = access.head_content(*at);
            }
            CurrentRun out{head->run_record, head->journal_record, std::nullopt, std::string(), std::nullopt};
            if (with_migration_plan) out.migration_plan = access.migration_plan(*at, head.get());
            if (full && full->publication_text) out.last_publication_bytes = *full->publication_text;
            out.lease = access.lease(*at, head.get());
            return out;
        });
    });
}

std::optional<ProgramRunPublicationHead> MemoryV3Reader::run_publication_head(std::string_view owner, std::string_view run_id) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).run_publication_head(owner, run_id);
}

std::optional<ProgramCommandPublicationHead> MemoryV3Reader::command_publication_head(std::string_view owner, std::string_view run_id) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).command_publication_head(owner, run_id);
}

std::optional<ProgramRunRecord> MemoryV3Reader::run(std::string_view owner, std::string_view run_id) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).run(owner, run_id);
}

std::optional<ProgramJournalRecord> MemoryV3Reader::latest(std::string_view owner, std::string_view run_id) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).latest(owner, run_id);
}

std::vector<ProgramEvent> MemoryV3Reader::events(std::string_view owner, std::string_view run_id, std::uint64_t after) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).events(owner, run_id, after);
}

std::vector<ProgramEffectOutboxEntry> MemoryV3Reader::effects(std::string_view owner, std::string_view run_id, std::uint64_t after) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).effects(owner, run_id, after);
}

std::vector<ProgramJavaScriptCommandJournalEntry> MemoryV3Reader::javascript_commands(std::string_view owner, std::string_view run_id,
                                                                                      std::uint64_t after) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).javascript_commands(owner, run_id, after);
}

std::vector<ProgramContextPublication> MemoryV3Reader::context_publications(std::string_view owner, std::string_view run_id,
                                                                            std::uint64_t after) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).context_publications(owner, run_id, after);
}

std::vector<ProgramChildSynthesisRecord> MemoryV3Reader::child_syntheses(std::string_view owner, std::string_view run_id) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).child_syntheses(owner, run_id);
}

std::vector<HookOutboxEntry> MemoryV3Reader::hook_outbox_entries(std::string_view owner, std::string_view run_id) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).hook_outbox_entries(owner, run_id);
}

std::optional<MigrationPlan> MemoryV3Reader::migration_plan(std::string_view owner, std::string_view run_id) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).migration_plan(owner, run_id);
}

std::optional<ProgramRunLineage> MemoryV3Reader::lineage(std::string_view owner, std::string_view lineage_id) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).lineage(owner, lineage_id);
}

std::optional<ProgramRunLineage> MemoryV3Reader::run_lineage(std::string_view owner, std::string_view run_id) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).run_lineage(owner, run_id);
}

std::optional<ProgramRunLineage> MemoryV3Reader::lineage_head(std::string_view owner, std::string_view lineage_id,
                                                              std::string_view head_id) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).lineage_head(owner, lineage_id, head_id);
}

std::optional<ProgramRunGeneration> MemoryV3Reader::generation(std::string_view owner, std::string_view lineage_id,
                                                               std::uint64_t generation) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).generation(owner, lineage_id, generation);
}

std::optional<ProgramTransitionPublication> MemoryV3Reader::generation_initial_publication(std::string_view owner,
                                                                                           std::string_view lineage_id,
                                                                                           std::uint64_t generation) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).generation_initial_publication(owner, lineage_id, generation);
}

std::optional<GraphMigrationCapsule> MemoryV3Reader::graph_migration_capsule(std::string_view owner, std::string_view run_id,
                                                                             std::string_view source_lineage_head_id) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).graph_migration_capsule(owner, run_id, source_lineage_head_id);
}

std::optional<ProgramExecutionLease> MemoryV3Reader::execution_lease(std::string_view owner, std::string_view run_id) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).execution_lease(owner, run_id);
}

std::optional<ProgramChildRelationHead> MemoryV3Reader::child_relation_head(std::string_view owner, std::string_view parent_run_id) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).child_relation_head(owner, parent_run_id);
}

std::optional<ProgramChildRelation> MemoryV3Reader::child_relation(std::string_view owner, std::string_view parent_run_id,
                                                                   std::string_view child_run_id) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).child_relation(owner, parent_run_id, child_run_id);
}

std::vector<ProgramChildRelation> MemoryV3Reader::child_relations(std::string_view owner, std::string_view parent_run_id,
                                                                  bool open_only) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).child_relations(owner, parent_run_id, open_only);
}

bool MemoryV3Reader::writer_is_stale(std::string_view owner, std::string_view run_id, std::uint64_t expected_fence) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).writer_is_stale(owner, run_id, expected_fence);
}

std::optional<V3Reader::VerifiedHistory> MemoryV3Reader::histories_with_head(std::string_view owner,
                                                                             std::string_view run_id) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).histories_with_head(owner, run_id);
}

std::optional<CurrentRun> MemoryV3Reader::current_run(std::string_view owner, std::string_view run_id, std::string_view request_journal_id,
                                                      bool with_migration_plan) const {
    MemoryV3LayoutAdapter adapter(storage_->layout());
    return V3Reader(make_v3_codec_env(storage_->codec()), adapter).current_run(owner, run_id, request_journal_id, with_migration_plan);
}

// ---------------------------------------------------------------------------------------------------------------------
// The validator's reads.
// ---------------------------------------------------------------------------------------------------------------------

struct GenerationMemoKey {
    std::string   lineage_id;
    std::uint64_t ordinal = 0;
};
struct GenerationMemoKeyView {
    std::string_view lineage_id;
    std::uint64_t    ordinal = 0;
};
struct GenerationMemoLess {
    using is_transparent = void;
    template <class A, class B>
    bool operator()(const A& a, const B& b) const noexcept {
        const std::string_view a_id = a.lineage_id;
        const std::string_view b_id = b.lineage_id;
        if (a_id != b_id) return a_id < b_id;
        return a.ordinal < b.ordinal;
    }
};
struct RelationMemoKey {
    std::string parent_run_id;
    std::string child_run_id;
};
struct RelationMemoKeyView {
    std::string_view parent_run_id;
    std::string_view child_run_id;
};
struct RelationMemoLess {
    using is_transparent = void;
    template <class A, class B>
    bool operator()(const A& a, const B& b) const noexcept {
        const std::string_view a_parent = a.parent_run_id;
        const std::string_view b_parent = b.parent_run_id;
        if (a_parent != b_parent) return a_parent < b_parent;
        return std::string_view(a.child_run_id) < std::string_view(b.child_run_id);
    }
};

struct V3Reads::Impl {
    Impl(V3CodecEnv env_value, const V3LayoutSource& layout_value, std::string_view owner_scope)
        : env(env_value), layout(&layout_value), owner(owner_scope), reader(env_value, layout_value) {}
    V3CodecEnv                         env;
    const V3LayoutSource*              layout;
    std::string                        owner;
    V3Reader                           reader;
    std::map<std::uint64_t, Histories> memo;  // by run ordinal; nodes stay where they are, so a Borrowed can point at one
    std::map<std::string, std::optional<ProgramRunRecord>, std::less<>>                     run_records;
    std::map<std::string, std::optional<ProgramJournalRecord>, std::less<>>                 journal_records;
    std::map<std::string, std::optional<ProgramRunLineage>, std::less<>>                    lineage_heads;
    std::map<GenerationMemoKey, std::optional<ProgramRunGeneration>, GenerationMemoLess>    generations;
    std::map<std::string, std::optional<std::string>, std::less<>>                          run_lineage_ids;
    std::map<std::string, std::optional<ProgramChildRelationHead>, std::less<>>             relation_heads;
    std::map<RelationMemoKey, std::optional<ProgramChildRelation>, RelationMemoLess>        relation_rows;

    void load_run_and_journal(std::string_view run_id) {
        std::optional<ProgramRunRecord>     run_val;
        std::optional<ProgramJournalRecord> journal_val;
        with_verified_keeps(env, [&](const V3CodecEnv& scoped_env) {
            with_access(scoped_env, *layout, [&](const Access& access) {
                const auto at = access.run(owner, run_id);
                if (!at) return;
                const auto content = access.head_content(*at);
                run_val            = content->run_record;
                journal_val        = content->journal_record;
            });
        });
        std::string key(run_id);
        run_records.try_emplace(key, std::move(run_val));
        journal_records.try_emplace(std::move(key), std::move(journal_val));
    }

    // The histories of a run, replayed once; null for a run that does not exist.
    const Histories* histories(std::string_view run_id) {
        return with_verified_keeps(env, [&](const V3CodecEnv& scoped_env) -> const Histories* {
            return with_access(scoped_env, *layout, [&](const Access& access) -> const Histories* {
                const auto at = access.run(owner, run_id);
                if (!at) return nullptr;
                const auto found = memo.find(at->run);
                if (found != memo.end()) return &found->second;
                // The validator asks for several of the histories of a run: one replay builds them all.
                return &memo.emplace(at->run, access.histories(*at, HistoryNeeds{true, true, true, true, true})).first->second;
            });
        });
    }
};

V3Reads::V3Reads(V3CodecEnv env, const V3LayoutSource& layout, std::string_view owner_scope)
    : impl_(std::make_unique<Impl>(env, layout, owner_scope)) {}
V3Reads::~V3Reads() = default;

std::optional<GraphMigrationCapsule> V3Reads::graph_migration_capsule(std::string_view run_id, std::string_view lineage_head_id) {
    return impl_->reader.graph_migration_capsule(impl_->owner, run_id, lineage_head_id);
}

bool V3Reads::effect_id_published(std::string_view run_id, std::string_view effect_id) {
    return with_access(impl_->env, *impl_->layout, [&](const Access& access) -> bool {
        const auto owner_ordinal = access.owner(impl_->owner);
        if (!owner_ordinal || run_id.empty()) return false;
        const auto run_ordinal = access.layout().find_run(*owner_ordinal, run_id);
        if (!run_ordinal) return false;
        return access.layout().effect_id_segment(*owner_ordinal, *run_ordinal, index_digest(effect_id)).has_value();
    });
}

transition::Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>> V3Reads::command_log(std::string_view run_id) {
    const Histories* found = impl_->histories(run_id);
    if (found == nullptr) return transition::Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>>(std::vector<ProgramJavaScriptCommandJournalEntry>{});
    return transition::Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>>(found->commands);
}

std::optional<ProgramJavaScriptCommandJournalEntry> V3Reads::latest_command(std::string_view run_id) {
    return with_verified_keeps(impl_->env,
                               [&](const V3CodecEnv& scoped_env) -> std::optional<ProgramJavaScriptCommandJournalEntry> {
                                   return with_access(
                                       scoped_env, *impl_->layout,
                                       [&](const Access& access) -> std::optional<ProgramJavaScriptCommandJournalEntry> {
                                           const auto at = access.run(impl_->owner, run_id);
                                           if (!at) return std::nullopt;
                                           return access.latest_command(*at, nullptr);
                                       });
                               });
}

std::optional<ProgramRunRecord> V3Reads::run_record(std::string_view run_id, Lock) {
    if (const auto found = impl_->run_records.find(run_id); found != impl_->run_records.end()) {
        return found->second;
    }
    impl_->load_run_and_journal(run_id);
    return impl_->run_records.find(run_id)->second;
}

std::optional<ProgramRunLineage> V3Reads::lineage_head(std::string_view lineage_id, Lock) {
    if (const auto found = impl_->lineage_heads.find(lineage_id); found != impl_->lineage_heads.end()) {
        return found->second;
    }
    auto value = impl_->reader.lineage(impl_->owner, lineage_id);
    return impl_->lineage_heads.emplace(std::string(lineage_id), std::move(value)).first->second;
}

std::optional<ProgramRunGeneration> V3Reads::generation(std::string_view lineage_id, std::uint64_t ordinal) {
    const GenerationMemoKeyView key_view{lineage_id, ordinal};
    if (const auto found = impl_->generations.find(key_view); found != impl_->generations.end()) {
        return found->second;
    }
    auto value = impl_->reader.generation(impl_->owner, lineage_id, ordinal);
    return impl_->generations
        .emplace(GenerationMemoKey{std::string(lineage_id), ordinal}, std::move(value))
        .first->second;
}

std::optional<std::string> V3Reads::run_lineage_id(std::string_view run_id) {
    if (const auto found = impl_->run_lineage_ids.find(run_id); found != impl_->run_lineage_ids.end()) {
        return found->second;
    }
    std::optional<ProgramRunLineage> lineage;
    bool                             can_seed_lineage_head = false;
    with_verified_keeps(impl_->env, [&](const V3CodecEnv& scoped_env) {
        with_access(scoped_env, *impl_->layout, [&](const Access& access) {
            const auto at = access.run(impl_->owner, run_id);
            if (!at) return;
            const auto ordinal = access.layout().run_lineage(at->run);
            if (!ordinal) return;
            const auto ref = access.layout().lineage_ref(*ordinal);
            if (!ref) corrupt(CorruptReason::NoTableRow, "the run names a lineage the layout holds no ref for");
            lineage = read_v3_lineage_head_cached(access, *ordinal, *ref);
            if (lineage && !impl_->lineage_heads.contains(lineage->lineage_id())) {
                const auto by_id = access.layout().find_lineage(at->owner, lineage->lineage_id());
                can_seed_lineage_head = by_id.has_value() && *by_id == *ordinal;
            }
        });
    });
    if (!lineage) {
        impl_->run_lineage_ids.emplace(std::string(run_id), std::nullopt);
        return std::nullopt;
    }
    std::string lineage_id = lineage->lineage_id();
    impl_->run_lineage_ids.emplace(std::string(run_id), lineage_id);
    if (can_seed_lineage_head) {
        impl_->lineage_heads.try_emplace(lineage_id, std::move(*lineage));
    }
    return lineage_id;
}

transition::Borrowed<std::vector<ProgramContextPublication>> V3Reads::context_history(std::string_view run_id) {
    const Histories* found = impl_->histories(run_id);
    if (found == nullptr) return transition::Borrowed<std::vector<ProgramContextPublication>>(std::vector<ProgramContextPublication>{});
    return transition::Borrowed<std::vector<ProgramContextPublication>>(found->contexts);
}

transition::TransitionReads::LatestContextPublication V3Reads::latest_context_publication(std::string_view run_id) {
    const Histories* found = impl_->histories(run_id);
    if (found == nullptr) return {true, std::nullopt};
    if (!context_history_is_intact(found->contexts)) return {false, std::nullopt};
    if (found->contexts.empty()) return {true, std::nullopt};
    return {true, found->contexts.back()};
}

bool V3Reads::context_history_is_intact(const std::vector<ProgramContextPublication>& history) {
    return transition::context_chain_is_intact(history);
}

transition::Borrowed<std::vector<ProgramChildSynthesisRecord>> V3Reads::synthesis_heads(std::string_view run_id) {
    const Histories* found = impl_->histories(run_id);
    if (found == nullptr) return transition::Borrowed<std::vector<ProgramChildSynthesisRecord>>(std::vector<ProgramChildSynthesisRecord>{});
    return transition::Borrowed<std::vector<ProgramChildSynthesisRecord>>(found->syntheses);
}

transition::Borrowed<std::vector<HookOutboxEntry>> V3Reads::hook_heads(
    std::string_view run_id, const ProgramRunRecord& run) {
    const Histories* found = impl_->histories(run_id);
    if (found == nullptr) {
        return transition::Borrowed<std::vector<HookOutboxEntry>>(std::vector<HookOutboxEntry>{});
    }
    if (!found->invalid_hook_invocations.empty()) {
        throw std::invalid_argument("Stored v3 hook outbox transition is corrupt");
    }
    for (const auto& entry : found->hooks) {
        validate_program_hook_outbox_entry(entry, run);
    }
    return transition::Borrowed<std::vector<HookOutboxEntry>>(found->hooks);
}

std::optional<HookOutboxEntry> V3Reads::hook_head_for_invocation(
    std::string_view run_id, std::string_view invocation_id, const ProgramRunRecord& run) {
    const Histories* found = impl_->histories(run_id);
    if (found == nullptr) return std::nullopt;
    if (found->invalid_hook_invocations.contains(invocation_id)) {
        throw std::invalid_argument("Stored v3 hook outbox transition is corrupt");
    }
    const auto& hooks = found->hooks;
    const auto  it    = std::lower_bound(
        hooks.begin(), hooks.end(), invocation_id,
        [](const HookOutboxEntry& entry, std::string_view id) {
            return entry.data().invocation.id() < id;
        });
    if (it == hooks.end() || it->data().invocation.id() != invocation_id) return std::nullopt;
    validate_program_hook_outbox_entry(*it, run);
    return *it;
}

std::optional<ProgramJournalRecord> V3Reads::journal_record(std::string_view run_id, Lock) {
    if (const auto found = impl_->journal_records.find(run_id); found != impl_->journal_records.end()) {
        return found->second;
    }
    impl_->load_run_and_journal(run_id);
    return impl_->journal_records.find(run_id)->second;
}

std::optional<ProgramChildRelationHead> V3Reads::relation_head(std::string_view parent_run_id, Lock) {
    if (const auto found = impl_->relation_heads.find(parent_run_id); found != impl_->relation_heads.end()) {
        return found->second;
    }
    auto value = impl_->reader.child_relation_head(impl_->owner, parent_run_id);
    return impl_->relation_heads.emplace(std::string(parent_run_id), std::move(value)).first->second;
}

std::optional<ProgramChildRelation> V3Reads::relation_row(std::string_view parent_run_id, std::string_view child_run_id, Lock) {
    const RelationMemoKeyView key_view{parent_run_id, child_run_id};
    if (const auto found = impl_->relation_rows.find(key_view); found != impl_->relation_rows.end()) {
        return found->second;
    }
    auto value = impl_->reader.child_relation(impl_->owner, parent_run_id, child_run_id);
    return impl_->relation_rows
        .emplace(RelationMemoKey{std::string(parent_run_id), std::string(child_run_id)}, std::move(value))
        .first->second;
}

struct MemoryV3Reads::Impl {
    Impl(const MemoryV3Storage& storage, std::string_view owner_scope)
        : adapter(storage.layout()),
          reads(make_v3_codec_env(storage.codec()), adapter, owner_scope) {}
    MemoryV3LayoutAdapter adapter;
    V3Reads               reads;
};

MemoryV3Reads::MemoryV3Reads(const MemoryV3Storage& storage, std::string_view owner_scope)
    : impl_(std::make_unique<Impl>(storage, owner_scope)) {}
MemoryV3Reads::~MemoryV3Reads() = default;

std::optional<GraphMigrationCapsule> MemoryV3Reads::graph_migration_capsule(std::string_view run_id, std::string_view lineage_head_id) {
    return impl_->reads.graph_migration_capsule(run_id, lineage_head_id);
}

bool MemoryV3Reads::effect_id_published(std::string_view run_id, std::string_view effect_id) {
    return impl_->reads.effect_id_published(run_id, effect_id);
}

transition::Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>> MemoryV3Reads::command_log(std::string_view run_id) {
    return impl_->reads.command_log(run_id);
}

std::optional<ProgramJavaScriptCommandJournalEntry> MemoryV3Reads::latest_command(std::string_view run_id) {
    return impl_->reads.latest_command(run_id);
}

std::optional<ProgramRunRecord> MemoryV3Reads::run_record(std::string_view run_id, Lock lock) {
    return impl_->reads.run_record(run_id, lock);
}

std::optional<ProgramRunLineage> MemoryV3Reads::lineage_head(std::string_view lineage_id, Lock lock) {
    return impl_->reads.lineage_head(lineage_id, lock);
}

std::optional<ProgramRunGeneration> MemoryV3Reads::generation(std::string_view lineage_id, std::uint64_t ordinal) {
    return impl_->reads.generation(lineage_id, ordinal);
}

std::optional<std::string> MemoryV3Reads::run_lineage_id(std::string_view run_id) {
    return impl_->reads.run_lineage_id(run_id);
}

transition::Borrowed<std::vector<ProgramContextPublication>> MemoryV3Reads::context_history(std::string_view run_id) {
    return impl_->reads.context_history(run_id);
}

transition::TransitionReads::LatestContextPublication MemoryV3Reads::latest_context_publication(std::string_view run_id) {
    return impl_->reads.latest_context_publication(run_id);
}

bool MemoryV3Reads::context_history_is_intact(const std::vector<ProgramContextPublication>& history) {
    return impl_->reads.context_history_is_intact(history);
}

transition::Borrowed<std::vector<ProgramChildSynthesisRecord>> MemoryV3Reads::synthesis_heads(std::string_view run_id) {
    return impl_->reads.synthesis_heads(run_id);
}

transition::Borrowed<std::vector<HookOutboxEntry>> MemoryV3Reads::hook_heads(std::string_view run_id, const ProgramRunRecord& run) {
    return impl_->reads.hook_heads(run_id, run);
}

std::optional<HookOutboxEntry> MemoryV3Reads::hook_head_for_invocation(
    std::string_view run_id, std::string_view invocation_id, const ProgramRunRecord& run) {
    return impl_->reads.hook_head_for_invocation(run_id, invocation_id, run);
}

std::optional<ProgramJournalRecord> MemoryV3Reads::journal_record(std::string_view run_id, Lock lock) {
    return impl_->reads.journal_record(run_id, lock);
}

std::optional<ProgramChildRelationHead> MemoryV3Reads::relation_head(std::string_view parent_run_id, Lock lock) {
    return impl_->reads.relation_head(parent_run_id, lock);
}

std::optional<ProgramChildRelation> MemoryV3Reads::relation_row(std::string_view parent_run_id, std::string_view child_run_id, Lock lock) {
    return impl_->reads.relation_row(parent_run_id, child_run_id, lock);
}

}  // namespace neograph::program::detail::memory_v3
