#include "js_v3_reads.h"

#include "js_v3_internal.h"

#include <utility>

namespace neograph::wasm {
using namespace detail;

struct JsV3Reads::Impl {
    explicit Impl(std::shared_ptr<JsV3State> shared_state)
        : state(std::move(shared_state)), v2(state->v2), has_v2_data(state->has_v2_data) {}

    std::shared_ptr<JsV3State> state;
    const JsV2Fallback&        v2;
    bool                       has_v2_data = true;

    asio::awaitable<std::shared_ptr<const LoadedProfiles>> ensure_profiles(bool force_refresh) {
        return state->ensure_profiles(force_refresh);
    }

    asio::awaitable<StreamLayout> route_run(JsV3LayoutSnapshot& snapshot, std::string_view owner,
                                            std::string_view run_id) {
        return state->route_run(snapshot, owner, run_id);
    }

    asio::awaitable<StreamLayout> route_lineage(JsV3LayoutSnapshot& snapshot, std::string_view owner,
                                                std::string_view lineage_id) {
        return state->route_lineage(snapshot, owner, lineage_id);
    }

    asio::awaitable<StreamLayout> route_relation(JsV3LayoutSnapshot& snapshot, std::string_view owner,
                                                 std::string_view parent_run_id) {
        return state->route_relation(snapshot, owner, parent_run_id);
    }

    template <typename Fn>
    auto run_v3_sync(std::shared_ptr<const LoadedProfiles>& profiles, JsV3LayoutSnapshot& snapshot, Fn&& fn,
                     bool use_shared_blob_cache = true)
        -> asio::awaitable<decltype(fn(std::declval<const memory_v3::V3Reader&>()))> {
        return state->run_v3_sync(profiles, snapshot, std::forward<Fn>(fn), use_shared_blob_cache);
    }

    template <typename Fn>
    auto run_snapshot(JsV3LayoutSnapshot& snapshot, Fn&& fn) -> asio::awaitable<decltype(fn(snapshot))> {
        return state->run_snapshot(snapshot, std::forward<Fn>(fn));
    }

    asio::awaitable<SeededV2Base> fetch_seeded_v2_base(std::string_view owner, std::string_view run_id) {
        return state->fetch_seeded_v2_base(owner, run_id);
    }

    asio::awaitable<SplicedHistories> load_seeded_histories(std::shared_ptr<const LoadedProfiles>& profiles,
                                                            JsV3LayoutSnapshot&                    snapshot,
                                                            std::string_view                       owner,
                                                            std::string_view                       run_id,
                                                            bool check_hook_transitions) {
        return state->load_seeded_histories(profiles, snapshot, owner, run_id, check_hook_transitions);
    }
};

JsV3Reads::JsV3Reads(std::shared_ptr<detail::JsV3State> state)
    : impl_(std::make_shared<Impl>(std::move(state))) {}

JsV3Reads::JsV3Reads(JsBinaryCallFn binary_call, JsV2Fallback v2, bool has_v2_data)
    : impl_(std::make_shared<Impl>(std::make_shared<detail::JsV3State>(
          std::move(binary_call), std::move(v2), has_v2_data, false, false, JsStoreAdaptOptions{}))) {}

JsV3Reads::~JsV3Reads() = default;

asio::awaitable<std::optional<program::ProgramRunRecord>> JsV3Reads::load(
    std::string_view owner_scope, std::string_view run_id) const {
    auto              self  = impl_;
    const std::string owner(owner_scope);
    const std::string run(run_id);
    if (owner.empty() || run.empty()) co_return std::nullopt;
    auto               profiles = co_await self->ensure_profiles(false);
    JsV3LayoutSnapshot snapshot(profiles->data_version);
    const auto         layout = co_await self->route_run(snapshot, owner, run);
    if (layout == StreamLayout::Absent) co_return std::nullopt;
    if (layout == StreamLayout::V2) co_return co_await self->v2.load(owner, run);
    co_return co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
        return r.run(owner, run);
    });
}

asio::awaitable<std::optional<program::ProgramJournalRecord>> JsV3Reads::latest(
    std::string_view owner_scope, std::string_view run_id) const {
    auto              self  = impl_;
    const std::string owner(owner_scope);
    const std::string run(run_id);
    if (owner.empty() || run.empty()) co_return std::nullopt;
    auto               profiles = co_await self->ensure_profiles(false);
    JsV3LayoutSnapshot snapshot(profiles->data_version);
    const auto         layout = co_await self->route_run(snapshot, owner, run);
    if (layout == StreamLayout::Absent) co_return std::nullopt;
    if (layout == StreamLayout::V2) co_return co_await self->v2.latest(owner, run);
    co_return co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
        return r.latest(owner, run);
    });
}

asio::awaitable<std::optional<program::ProgramRunPublicationHead>> JsV3Reads::load_run_publication_head(
    std::string_view owner_scope, std::string_view run_id) const {
    auto              self  = impl_;
    const std::string owner(owner_scope);
    const std::string run(run_id);
    if (owner.empty() || run.empty()) co_return std::nullopt;
    auto               profiles = co_await self->ensure_profiles(false);
    JsV3LayoutSnapshot snapshot(profiles->data_version);
    const auto         layout = co_await self->route_run(snapshot, owner, run);
    if (layout == StreamLayout::Absent) co_return std::nullopt;
    if (layout == StreamLayout::V2) co_return co_await self->v2.load_run_publication_head(owner, run);
    co_return co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
        return r.run_publication_head(owner, run);
    });
}

asio::awaitable<std::vector<program::ProgramEvent>> JsV3Reads::load_events(
    std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const {
    auto              self  = impl_;
    const std::string owner(owner_scope);
    const std::string run(run_id);
    if (owner.empty() || run.empty()) co_return std::vector<program::ProgramEvent>{};
    auto               profiles = co_await self->ensure_profiles(false);
    JsV3LayoutSnapshot snapshot(profiles->data_version);
    const auto         layout = co_await self->route_run(snapshot, owner, run);
    if (layout == StreamLayout::Absent) co_return std::vector<program::ProgramEvent>{};
    if (layout == StreamLayout::V2) co_return co_await self->v2.load_events(owner, run, after_sequence);
    if (layout == StreamLayout::V3) {
        co_return co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
            return r.events(owner, run, after_sequence);
        });
    }
    auto v3_tail = co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
        return r.events_with_boundary(owner, run, after_sequence);
    });
    if (!v3_tail.reached_first_v3) co_return std::move(v3_tail.entries);
    const auto v2_run     = co_await self->v2.load(owner, run);
    const auto v2_entries = (v3_tail.earliest_before && *v3_tail.earliest_before > after_sequence)
                                ? co_await self->v2.load_events(owner, run, after_sequence)
                                : std::vector<program::ProgramEvent>{};
    co_return splice_counted_tail_from_v2(
        after_sequence, memory_v3::HistoryReason::EventSequence, "event",
        [&] { return std::move(v3_tail); },
        v2_run,
        [](const program::ProgramRunRecord& rec) { return rec.event_sequence(); },
        v2_entries,
        [](const program::ProgramEvent& ev) { return ev.sequence; });
}

asio::awaitable<std::vector<program::ProgramEffectOutboxEntry>> JsV3Reads::load_effects(
    std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const {
    auto              self  = impl_;
    const std::string owner(owner_scope);
    const std::string run(run_id);
    if (owner.empty() || run.empty()) co_return std::vector<program::ProgramEffectOutboxEntry>{};
    auto               profiles = co_await self->ensure_profiles(false);
    JsV3LayoutSnapshot snapshot(profiles->data_version);
    const auto         layout = co_await self->route_run(snapshot, owner, run);
    if (layout == StreamLayout::Absent) co_return std::vector<program::ProgramEffectOutboxEntry>{};
    if (layout == StreamLayout::V2) co_return co_await self->v2.load_effects(owner, run, after_sequence);
    if (layout == StreamLayout::V3) {
        co_return co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
            return r.effects(owner, run, after_sequence);
        });
    }
    auto v3_tail = co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
        return r.effects_with_boundary(owner, run, after_sequence);
    });
    if (!v3_tail.reached_first_v3) co_return std::move(v3_tail.entries);
    const auto v2_run     = co_await self->v2.load(owner, run);
    const auto v2_entries = (v3_tail.earliest_before && *v3_tail.earliest_before > after_sequence)
                                ? co_await self->v2.load_effects(owner, run, after_sequence)
                                : std::vector<program::ProgramEffectOutboxEntry>{};
    co_return splice_counted_tail_from_v2(
        after_sequence, memory_v3::HistoryReason::EffectSequence, "effect",
        [&] { return std::move(v3_tail); },
        v2_run,
        [](const program::ProgramRunRecord& rec) { return rec.effect_sequence(); },
        v2_entries,
        [](const program::ProgramEffectOutboxEntry& eff) { return eff.sequence(); });
}

asio::awaitable<std::vector<program::ProgramJavaScriptCommandJournalEntry>> JsV3Reads::load_javascript_commands(
    std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const {
    auto              self  = impl_;
    const std::string owner(owner_scope);
    const std::string run(run_id);
    if (owner.empty() || run.empty()) {
        co_return std::vector<program::ProgramJavaScriptCommandJournalEntry>{};
    }
    auto               profiles = co_await self->ensure_profiles(false);
    JsV3LayoutSnapshot snapshot(profiles->data_version);
    const auto         layout = co_await self->route_run(snapshot, owner, run);
    if (layout == StreamLayout::Absent) {
        co_return std::vector<program::ProgramJavaScriptCommandJournalEntry>{};
    }
    if (layout == StreamLayout::V2) {
        co_return co_await self->v2.load_javascript_commands(owner, run, after_sequence);
    }
    if (layout == StreamLayout::V3) {
        co_return co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
            return r.javascript_commands(owner, run, after_sequence);
        });
    }
    auto v3_tail = co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
        return r.javascript_commands_with_boundary(owner, run, after_sequence);
    });
    if (!v3_tail.reached_first_v3) co_return std::move(v3_tail.commands);
    const auto          v2_all        = co_await self->v2.load_javascript_commands(owner, run, 0);
    const std::uint64_t expected_next = v2_all.empty() ? 1 : v2_all.back().sequence() + 1;
    if (v3_tail.earliest_sequence && *v3_tail.earliest_sequence != expected_next) {
        throw memory_v3::HistoryCorrupt(
            memory_v3::HistoryReason::CommandSequence,
            "v3 seeded commands do not follow the v2 command sequence");
    }
    std::vector<program::ProgramJavaScriptCommandJournalEntry> out;
    for (const auto& cmd : v2_all) {
        if (cmd.sequence() > after_sequence) out.push_back(cmd);
    }
    out.insert(out.end(),
               std::make_move_iterator(v3_tail.commands.begin()),
               std::make_move_iterator(v3_tail.commands.end()));
    co_return out;
}

asio::awaitable<std::optional<program::ProgramCommandPublicationHead>> JsV3Reads::load_command_publication_head(
    std::string_view owner_scope, std::string_view run_id) const {
    auto              self  = impl_;
    const std::string owner(owner_scope);
    const std::string run(run_id);
    if (owner.empty() || run.empty()) co_return std::nullopt;
    auto               profiles = co_await self->ensure_profiles(false);
    JsV3LayoutSnapshot snapshot(profiles->data_version);
    const auto         layout = co_await self->route_run(snapshot, owner, run);
    if (layout == StreamLayout::Absent) co_return std::nullopt;
    if (layout == StreamLayout::V2) co_return co_await self->v2.load_command_publication_head(owner, run);
    auto head = co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
        return r.command_publication_head(owner, run);
    });
    if (layout == StreamLayout::V3Seeded && head && !head->latest_command) {
        if (auto v2_head = co_await self->v2.load_command_publication_head(owner, run);
            v2_head && v2_head->latest_command) {
            head->latest_command = std::move(v2_head->latest_command);
            program::detail::validate_command_publication_head(*head, owner, run);
        }
    }
    co_return head;
}

asio::awaitable<std::vector<program::ProgramContextPublication>> JsV3Reads::load_context_publications(
    std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const {
    auto              self  = impl_;
    const std::string owner(owner_scope);
    const std::string run(run_id);
    if (owner.empty() || run.empty()) co_return std::vector<program::ProgramContextPublication>{};
    auto               profiles = co_await self->ensure_profiles(false);
    JsV3LayoutSnapshot snapshot(profiles->data_version);
    const auto         layout = co_await self->route_run(snapshot, owner, run);
    if (layout == StreamLayout::Absent) co_return std::vector<program::ProgramContextPublication>{};
    if (layout == StreamLayout::V2) {
        co_return co_await self->v2.load_context_publications(owner, run, after_sequence);
    }
    if (layout == StreamLayout::V3) {
        co_return co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
            return verified_v3_context_publications(r, owner, run, after_sequence);
        });
    }
    auto histories = co_await self->load_seeded_histories(profiles, snapshot, owner, run, false);
    if (!transition::context_chain_is_intact(histories.contexts)) {
        throw std::invalid_argument("Stored Program context history is not contiguous");
    }
    std::vector<program::ProgramContextPublication> out;
    for (auto& ctx : histories.contexts) {
        if (ctx.epoch.sequence() > after_sequence) out.push_back(std::move(ctx));
    }
    co_return out;
}

asio::awaitable<std::vector<HookOutboxEntry>> JsV3Reads::load_hook_outbox_entries(
    std::string_view owner_scope, std::string_view run_id) const {
    auto              self  = impl_;
    const std::string owner(owner_scope);
    const std::string run(run_id);
    if (owner.empty() || run.empty()) co_return std::vector<HookOutboxEntry>{};
    auto               profiles = co_await self->ensure_profiles(false);
    JsV3LayoutSnapshot snapshot(profiles->data_version);
    const auto         layout = co_await self->route_run(snapshot, owner, run);
    if (layout == StreamLayout::Absent) co_return std::vector<HookOutboxEntry>{};
    if (layout == StreamLayout::V2) co_return co_await self->v2.load_hook_outbox_entries(owner, run);
    if (layout == StreamLayout::V3) {
        co_return co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
            return verified_v3_hook_outbox_entries(r, owner, run);
        });
    }
    auto histories = co_await self->load_seeded_histories(profiles, snapshot, owner, run, false);
    if (!program::is_valid_program_hook_history_append({}, histories.hooks, histories.run_record)) {
        throw std::invalid_argument("Stored Program hook outbox history is corrupt");
    }
    co_return std::move(histories.hooks);
}

asio::awaitable<void> JsV3Reads::verify_stored_history(std::string_view owner_scope,
                                                       std::string_view run_id) const {
    auto              self  = impl_;
    const std::string owner(owner_scope);
    const std::string run(run_id);
    if (owner.empty() || run.empty()) co_return;
    auto               profiles = co_await self->ensure_profiles(false);
    JsV3LayoutSnapshot snapshot(profiles->data_version);
    const auto         layout = co_await self->route_run(snapshot, owner, run);
    if (layout == StreamLayout::Absent) co_return;
    if (layout == StreamLayout::V2) {
        co_await self->v2.verify_stored_history(owner, run);
        co_return;
    }
    if (layout == StreamLayout::V3) {
        co_await self->run_v3_sync(
            profiles, snapshot,
            [&](const memory_v3::V3Reader& r) {
                const auto history = r.histories_with_head(owner, run);
                if (!history) return;
                if (!transition::context_chain_is_intact(history->contexts)) {
                    throw std::invalid_argument("Stored Program context history is not contiguous");
                }
                if (!program::is_valid_program_hook_history_append({}, history->hooks, history->run_record)) {
                    throw std::invalid_argument("Stored Program hook outbox history is corrupt");
                }
                memory_v3::verify_v3_run_shared_blobs(
                    self->state->read_codec_env(*profiles, false), snapshot, owner, run, &history->run_record);
            },
            false);
        co_return;
    }
    // Verify V3Seeded events, effects, contexts, hooks, and hook transitions across the v2/v3 seam.
    auto v3_ev_tail = co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
        return r.events_with_boundary(owner, run, 0);
    });
    if (v3_ev_tail.reached_first_v3) {
        const auto v2_run = co_await self->v2.load(owner, run);
        const auto v2_ev  = co_await self->v2.load_events(owner, run, 0);
        (void)splice_counted_tail_from_v2(
            0, memory_v3::HistoryReason::EventSequence, "event",
            [&] { return std::move(v3_ev_tail); },
            v2_run,
            [](const program::ProgramRunRecord& rec) { return rec.event_sequence(); },
            v2_ev,
            [](const program::ProgramEvent& ev) { return ev.sequence; });
    }
    auto v3_eff_tail = co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
        return r.effects_with_boundary(owner, run, 0);
    });
    if (v3_eff_tail.reached_first_v3) {
        const auto v2_run = co_await self->v2.load(owner, run);
        const auto v2_eff = co_await self->v2.load_effects(owner, run, 0);
        (void)splice_counted_tail_from_v2(
            0, memory_v3::HistoryReason::EffectSequence, "effect",
            [&] { return std::move(v3_eff_tail); },
            v2_run,
            [](const program::ProgramRunRecord& rec) { return rec.effect_sequence(); },
            v2_eff,
            [](const program::ProgramEffectOutboxEntry& eff) { return eff.sequence(); });
    }
    const auto histories = co_await self->load_seeded_histories(profiles, snapshot, owner, run, true);
    if (!transition::context_chain_is_intact(histories.contexts)) {
        throw std::invalid_argument("Stored Program context history is not contiguous");
    }
    if (!histories.invalid_hook_invocations.empty() ||
        !program::is_valid_program_hook_history_append({}, histories.hooks, histories.run_record)) {
        throw std::invalid_argument("Stored Program hook outbox history is corrupt");
    }
    co_await self->run_v3_sync(
        profiles, snapshot,
        [&](const memory_v3::V3Reader&) {
            memory_v3::verify_v3_run_shared_blobs(
                self->state->read_codec_env(*profiles, false), snapshot, owner, run, &histories.run_record);
        },
        false);
}

asio::awaitable<std::vector<program::ProgramChildSynthesisRecord>> JsV3Reads::load_child_syntheses(
    std::string_view owner_scope, std::string_view run_id) const {
    auto              self  = impl_;
    const std::string owner(owner_scope);
    const std::string run(run_id);
    if (owner.empty() || run.empty()) co_return std::vector<program::ProgramChildSynthesisRecord>{};
    auto               profiles = co_await self->ensure_profiles(false);
    JsV3LayoutSnapshot snapshot(profiles->data_version);
    const auto         layout = co_await self->route_run(snapshot, owner, run);
    if (layout == StreamLayout::Absent) co_return std::vector<program::ProgramChildSynthesisRecord>{};
    if (layout == StreamLayout::V2) co_return co_await self->v2.load_child_syntheses(owner, run);
    if (layout == StreamLayout::V3) {
        co_return co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
            return r.child_syntheses(owner, run);
        });
    }
    auto histories = co_await self->load_seeded_histories(profiles, snapshot, owner, run, false);
    co_return std::move(histories.syntheses);
}

asio::awaitable<std::optional<program::MigrationPlan>> JsV3Reads::load_migration_plan(
    std::string_view owner_scope, std::string_view run_id) const {
    auto              self  = impl_;
    const std::string owner(owner_scope);
    const std::string run(run_id);
    if (owner.empty() || run.empty()) co_return std::nullopt;
    auto               profiles = co_await self->ensure_profiles(false);
    JsV3LayoutSnapshot snapshot(profiles->data_version);
    const auto         layout = co_await self->route_run(snapshot, owner, run);
    if (layout == StreamLayout::Absent) co_return std::nullopt;
    if (layout == StreamLayout::V2 || layout == StreamLayout::V3Seeded) {
        co_return co_await self->v2.load_migration_plan(owner, run);
    }
    co_return co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
        return r.migration_plan(owner, run);
    });
}

asio::awaitable<std::optional<program::ProgramRunLineage>> JsV3Reads::load_lineage(
    std::string_view owner_scope, std::string_view lineage_id) const {
    auto              self  = impl_;
    const std::string owner(owner_scope);
    const std::string lin(lineage_id);
    if (owner.empty() || lin.empty()) co_return std::nullopt;
    auto               profiles = co_await self->ensure_profiles(false);
    JsV3LayoutSnapshot snapshot(profiles->data_version);
    const auto         layout = co_await self->route_lineage(snapshot, owner, lin);
    if (layout == StreamLayout::Absent) co_return std::nullopt;
    if (layout == StreamLayout::V2) co_return co_await self->v2.load_lineage(owner, lin);
    co_return co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
        return r.lineage(owner, lin);
    });
}

asio::awaitable<std::optional<program::ProgramRunLineage>> JsV3Reads::load_run_lineage(
    std::string_view owner_scope, std::string_view run_id) const {
    auto              self  = impl_;
    const std::string owner(owner_scope);
    const std::string run(run_id);
    if (owner.empty() || run.empty()) co_return std::nullopt;
    auto               profiles = co_await self->ensure_profiles(false);
    JsV3LayoutSnapshot snapshot(profiles->data_version);
    const auto         run_layout = co_await self->route_run(snapshot, owner, run);
    if (run_layout == StreamLayout::Absent) co_return std::nullopt;
    if (run_layout == StreamLayout::V3 || run_layout == StreamLayout::V3Seeded) {
        struct RunLineageLookup {
            std::optional<std::uint64_t> lineage_ordinal;
            std::optional<std::string>   lineage_id;
        };
        const auto found = co_await self->run_snapshot(snapshot, [&](JsV3LayoutSnapshot& s) -> RunLineageLookup {
            RunLineageLookup out;
            if (const auto owner_ord = s.find_owner(owner)) {
                if (const auto run_ord = s.find_run(*owner_ord, run)) {
                    out.lineage_ordinal = s.run_lineage(*run_ord);
                    if (out.lineage_ordinal) out.lineage_id = s.lineage_id_by_ordinal(*out.lineage_ordinal);
                }
            }
            return out;
        });
        if (found.lineage_ordinal) {
            if (found.lineage_id) {
                const auto lin_layout = co_await self->route_lineage(snapshot, owner, *found.lineage_id);
                if (lin_layout == StreamLayout::V3 || lin_layout == StreamLayout::V3Seeded) {
                    co_return co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
                        return r.lineage(owner, *found.lineage_id);
                    });
                }
                if (lin_layout == StreamLayout::V2) {
                    co_return co_await self->v2.load_lineage(owner, *found.lineage_id);
                }
            }
            co_return co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
                return r.run_lineage(owner, run);
            });
        }
        if (run_layout != StreamLayout::V3Seeded) co_return std::nullopt;
    }
    const auto v2_lin = co_await self->v2.load_run_lineage(owner, run);
    if (!v2_lin) co_return std::nullopt;
    const auto lin_layout = co_await self->route_lineage(snapshot, owner, v2_lin->lineage_id());
    if (lin_layout == StreamLayout::V3 || lin_layout == StreamLayout::V3Seeded) {
        co_return co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
            return r.lineage(owner, v2_lin->lineage_id());
        });
    }
    co_return v2_lin;
}

asio::awaitable<std::optional<program::ProgramRunLineage>> JsV3Reads::load_lineage_head(
    std::string_view owner_scope, std::string_view lineage_id, std::string_view head_id) const {
    auto              self  = impl_;
    const std::string owner(owner_scope);
    const std::string lin(lineage_id);
    const std::string head(head_id);
    if (owner.empty() || lin.empty() || head.empty()) co_return std::nullopt;
    auto               profiles = co_await self->ensure_profiles(false);
    JsV3LayoutSnapshot snapshot(profiles->data_version);
    const auto         layout = co_await self->route_lineage(snapshot, owner, lin);
    if (layout == StreamLayout::Absent) co_return std::nullopt;
    if (layout == StreamLayout::V2) co_return co_await self->v2.load_lineage_head(owner, lin, head);
    auto found = co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
        return r.lineage_head(owner, lin, head);
    });
    if (found || layout != StreamLayout::V3Seeded) co_return found;
    co_return co_await self->v2.load_lineage_head(owner, lin, head);
}

asio::awaitable<std::optional<program::ProgramRunGeneration>> JsV3Reads::load_generation(
    std::string_view owner_scope, std::string_view lineage_id, std::uint64_t generation) const {
    auto              self  = impl_;
    const std::string owner(owner_scope);
    const std::string lin(lineage_id);
    if (owner.empty() || lin.empty() || generation == 0) co_return std::nullopt;
    auto               profiles = co_await self->ensure_profiles(false);
    JsV3LayoutSnapshot snapshot(profiles->data_version);
    const auto         layout = co_await self->route_lineage(snapshot, owner, lin);
    if (layout == StreamLayout::Absent) co_return std::nullopt;
    if (layout == StreamLayout::V2) co_return co_await self->v2.load_generation(owner, lin, generation);
    auto found = co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
        return r.generation(owner, lin, generation);
    });
    if (found || layout != StreamLayout::V3Seeded) co_return found;
    co_return co_await self->v2.load_generation(owner, lin, generation);
}

asio::awaitable<std::optional<program::ProgramTransitionPublication>> JsV3Reads::load_generation_initial_publication(
    std::string_view owner_scope, std::string_view lineage_id, std::uint64_t generation) const {
    auto              self  = impl_;
    const std::string owner(owner_scope);
    const std::string lin(lineage_id);
    if (owner.empty() || lin.empty() || generation == 0) co_return std::nullopt;
    auto               profiles = co_await self->ensure_profiles(false);
    JsV3LayoutSnapshot snapshot(profiles->data_version);
    const auto         layout = co_await self->route_lineage(snapshot, owner, lin);
    if (layout == StreamLayout::Absent) co_return std::nullopt;
    if (layout == StreamLayout::V2) {
        co_return co_await self->v2.load_generation_initial_publication(owner, lin, generation);
    }
    auto found = co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
        return r.generation_initial_publication(owner, lin, generation);
    });
    if (found || layout != StreamLayout::V3Seeded) co_return found;
    co_return co_await self->v2.load_generation_initial_publication(owner, lin, generation);
}

asio::awaitable<std::optional<program::GraphMigrationCapsule>> JsV3Reads::load_graph_migration_capsule(
    std::string_view owner_scope, std::string_view source_run_id,
    std::string_view source_lineage_head_id) const {
    auto              self  = impl_;
    const std::string owner(owner_scope);
    const std::string src_run(source_run_id);
    const std::string src_head(source_lineage_head_id);
    if (owner.empty() || src_run.empty() || src_head.empty()) co_return std::nullopt;
    auto               profiles = co_await self->ensure_profiles(false);
    JsV3LayoutSnapshot snapshot(profiles->data_version);
    const auto         layout = co_await self->route_run(snapshot, owner, src_run);
    if (layout == StreamLayout::Absent) co_return std::nullopt;
    if (layout == StreamLayout::V2) {
        co_return co_await self->v2.load_graph_migration_capsule(owner, src_run, src_head);
    }
    auto found = co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
        return r.graph_migration_capsule(owner, src_run, src_head);
    });
    if (found || layout != StreamLayout::V3Seeded) co_return found;
    co_return co_await self->v2.load_graph_migration_capsule(owner, src_run, src_head);
}

asio::awaitable<std::optional<program::ProgramExecutionLease>> JsV3Reads::load_execution_lease(
    std::string_view owner_scope, std::string_view run_id) const {
    auto              self  = impl_;
    const std::string owner(owner_scope);
    const std::string run(run_id);
    if (owner.empty() || run.empty()) co_return std::nullopt;
    auto               profiles = co_await self->ensure_profiles(false);
    JsV3LayoutSnapshot snapshot(profiles->data_version);
    const auto         layout = co_await self->route_run(snapshot, owner, run);
    if (layout == StreamLayout::Absent) co_return std::nullopt;
    if (layout == StreamLayout::V2) co_return co_await self->v2.load_execution_lease(owner, run);
    co_return co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
        return r.execution_lease(owner, run);
    });
}

asio::awaitable<std::optional<program::ProgramChildRelationHead>> JsV3Reads::load_child_relation_head(
    std::string_view owner_scope, std::string_view parent_run_id) const {
    auto              self   = impl_;
    const std::string owner(owner_scope);
    const std::string parent(parent_run_id);
    if (owner.empty() || parent.empty()) co_return std::nullopt;
    auto               profiles = co_await self->ensure_profiles(false);
    JsV3LayoutSnapshot snapshot(profiles->data_version);
    const auto         layout = co_await self->route_relation(snapshot, owner, parent);
    if (layout == StreamLayout::Absent) co_return std::nullopt;
    if (layout == StreamLayout::V2) {
        co_return co_await self->v2.load_child_relation_head(owner, parent);
    }
    co_return co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
        return r.child_relation_head(owner, parent);
    });
}

asio::awaitable<std::optional<program::ProgramChildRelation>> JsV3Reads::load_child_relation(
    std::string_view owner_scope, std::string_view parent_run_id, std::string_view child_run_id) const {
    auto              self   = impl_;
    const std::string owner(owner_scope);
    const std::string parent(parent_run_id);
    const std::string child(child_run_id);
    if (owner.empty() || parent.empty() || child.empty()) co_return std::nullopt;
    auto               profiles = co_await self->ensure_profiles(false);
    JsV3LayoutSnapshot snapshot(profiles->data_version);
    const auto         layout = co_await self->route_relation(snapshot, owner, parent);
    if (layout == StreamLayout::Absent) co_return std::nullopt;
    if (layout == StreamLayout::V2) {
        co_return co_await self->v2.load_child_relation(owner, parent, child);
    }
    auto found = co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
        return r.child_relation(owner, parent, child);
    });
    if (found || layout != StreamLayout::V3Seeded) co_return found;
    co_return co_await self->v2.load_child_relation(owner, parent, child);
}

asio::awaitable<std::vector<program::ProgramChildRelation>> JsV3Reads::load_child_relations(
    std::string_view owner_scope, std::string_view parent_run_id, bool open_only) const {
    auto              self   = impl_;
    const std::string owner(owner_scope);
    const std::string parent(parent_run_id);
    if (owner.empty() || parent.empty()) co_return std::vector<program::ProgramChildRelation>{};
    auto               profiles = co_await self->ensure_profiles(false);
    JsV3LayoutSnapshot snapshot(profiles->data_version);
    const auto         layout = co_await self->route_relation(snapshot, owner, parent);
    if (layout == StreamLayout::Absent) co_return std::vector<program::ProgramChildRelation>{};
    if (layout == StreamLayout::V2) {
        co_return co_await self->v2.load_child_relations(owner, parent, open_only);
    }
    if (layout == StreamLayout::V3 || !self->has_v2_data) {
        auto v3_rows = co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
            return r.child_relations(owner, parent, open_only);
        });
        std::sort(v3_rows.begin(), v3_rows.end(),
                  [](const program::ProgramChildRelation& lhs, const program::ProgramChildRelation& rhs) {
                      if (lhs.ordinal() != rhs.ordinal()) return lhs.ordinal() < rhs.ordinal();
                      return lhs.child_run_id() < rhs.child_run_id();
                  });
        co_return v3_rows;
    }
    auto v2_rows = co_await self->v2.load_child_relations(owner, parent, false);
    auto v3_rows = co_await self->run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
        return r.child_relations(owner, parent, false);
    });
    const bool is_seeded = (layout == StreamLayout::V3Seeded);
    std::map<std::string, program::ProgramChildRelation, std::less<>> merged;
    for (auto& row : v2_rows) {
        const std::string key = row.child_run_id();
        merged.insert_or_assign(key, std::move(row));
    }
    for (auto& row : v3_rows) {
        const auto existing = merged.find(row.child_run_id());
        if (existing != merged.end() && is_seeded && row.row_version() <= existing->second.row_version()) {
            throw std::invalid_argument(
                "Stored seeded v3 child relation row version did not advance past legacy v2 row");
        }
        if (existing == merged.end() || row.row_version() >= existing->second.row_version()) {
            const std::string key = row.child_run_id();
            merged.insert_or_assign(key, std::move(row));
        }
    }
    std::vector<program::ProgramChildRelation> out;
    out.reserve(merged.size());
    for (auto& [child_id, row] : merged) {
        (void)child_id;
        if (!open_only || row.is_open()) out.push_back(std::move(row));
    }
    std::sort(out.begin(), out.end(),
              [](const program::ProgramChildRelation& lhs, const program::ProgramChildRelation& rhs) {
                  if (lhs.ordinal() != rhs.ordinal()) return lhs.ordinal() < rhs.ordinal();
                  return lhs.child_run_id() < rhs.child_run_id();
              });
    co_return out;
}

}  // namespace neograph::wasm
