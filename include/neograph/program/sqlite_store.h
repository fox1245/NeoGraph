/**
 * @file program/sqlite_store.h
 * @brief SQLite-backed ProgramStore implementation.
 */
#pragma once

#include <neograph/program/store.h>
#include <neograph/store_opened_in_another_process.h>

#include <memory>
#include <string>
#include <string_view>

#if defined(NEOGRAPH_PROGRAM_TESTING)
struct sqlite3;
#endif

namespace neograph::program {

/**
 * Transactional SQLite implementation of ProgramStore.
 *
 * A single connection is guarded by an internal mutex.  Publish and
 * activation compare-and-swap each use a database transaction, so a process
 * crash cannot expose a half-written bundle/version or activation pointer.
 *
 * A child made by fork opens a store of its own: the copy it inherited refuses
 * every operation, synchronous or awaitable, with StoreOpenedInAnotherProcess,
 * and destroying or assigning to the copy leaves the parent's connection alone.
 */
class NEOGRAPH_PROGRAM_API SQLiteProgramStore final : public SyncProgramStore {
public:
    enum class JournalMode {
        Wal,
        Rollback,
    };

    struct Options {
        using JournalMode = SQLiteProgramStore::JournalMode;
#if defined(__EMSCRIPTEN__) || defined(__wasi__)
        JournalMode journal_mode = JournalMode::Rollback;
#else
        JournalMode journal_mode = JournalMode::Wal;
#endif
    };

    explicit SQLiteProgramStore(std::string database_path);
    SQLiteProgramStore(std::string database_path, Options options);
    SQLiteProgramStore(SQLiteProgramStore&&) noexcept;
    SQLiteProgramStore& operator=(SQLiteProgramStore&&) noexcept;
    SQLiteProgramStore(const SQLiteProgramStore&) = delete;
    SQLiteProgramStore& operator=(const SQLiteProgramStore&) = delete;
    ~SQLiteProgramStore() override;

    void publish_admitted_sync(const ProgramBundle& bundle, const ProgramVersion& version) override;
    std::optional<ProgramBundle> get_bundle_sync(std::string_view id) const override;
    std::optional<ProgramVersion> get_version_sync(std::string_view id) const override;
    std::optional<ProgramBundle> get_bundle_sync(std::string_view owner_scope,
                                            std::string_view id) const override;
    std::optional<ProgramVersion> get_version_sync(std::string_view owner_scope,
                                              std::string_view id) const override;
    std::optional<ProgramActivation>
    get_activation_sync(std::string_view owner_scope) const override;
    std::optional<ProgramActivationBinding>
    get_active_binding_sync(std::string_view owner_scope) const override;
    ProgramActivationResult compare_activate_sync(std::string_view owner_scope,
                                             std::uint64_t    expected_generation,
                                             std::string_view version_id,
                                             std::string_view policy_snapshot_hash) override;
    std::vector<ProgramVersion> list_versions_sync(std::string_view owner_scope) const override;
    ProgramRetentionReport collect_garbage_sync(
        std::string_view owner_scope,
        const std::vector<std::string>& pinned_version_ids) override;
#if defined(NEOGRAPH_PROGRAM_TESTING)
    /// The store's database connection, for tests that watch what the store does with it.
    sqlite3* connection_for_testing() const noexcept;
#endif

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace neograph::program
