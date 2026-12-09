#include <neograph/sqlite_runtime_stores.h>
#include "canonical_json.h"
#include "process_generation.h"
#include "sqlite_wal.h"
#include <sqlite3.h>
#include <algorithm>
#include <limits>
#include <mutex>
#include <stdexcept>

namespace neograph { namespace {
using Clock = std::chrono::system_clock;
[[noreturn]] void fail(sqlite3* db, std::string_view what) { throw std::runtime_error("SQLite runtime store " + std::string(what) + ": " + (db ? sqlite3_errmsg(db) : "unavailable")); }
void exec(sqlite3* db, const char* sql) { char* error = nullptr; if (sqlite3_exec(db, sql, nullptr, nullptr, &error) != SQLITE_OK) { std::string message = error ? error : sqlite3_errmsg(db); sqlite3_free(error); throw std::runtime_error("SQLite runtime store schema: " + message); } }
class Stmt { public: Stmt(sqlite3* d, const char* s): db(d) { if(sqlite3_prepare_v2(d,s,-1,&p,nullptr)!=SQLITE_OK) fail(d,"prepare"); } ~Stmt(){sqlite3_finalize(p);} void text(int i,std::string_view v){if(v.size()>static_cast<size_t>(std::numeric_limits<int>::max()))throw std::overflow_error("SQLite text bind exceeds INT_MAX");if(sqlite3_bind_text(p,i,v.empty()?"":v.data(),static_cast<int>(v.size()),SQLITE_TRANSIENT)!=SQLITE_OK)fail(db,"bind");} void i64(int i,std::uint64_t v){if(v>static_cast<std::uint64_t>(std::numeric_limits<sqlite3_int64>::max()))throw std::overflow_error("SQLite integer overflow");if(sqlite3_bind_int64(p,i,static_cast<sqlite3_int64>(v))!=SQLITE_OK)fail(db,"bind");} bool row(){int r=sqlite3_step(p);if(r==SQLITE_ROW)return true;if(r==SQLITE_DONE)return false;fail(db,"step");} void done(){if(sqlite3_step(p)!=SQLITE_DONE)fail(db,"step");} sqlite3_stmt* get(){return p;} private:sqlite3* db;sqlite3_stmt* p=nullptr;};
class Tx { public: explicit Tx(sqlite3* d):db(d){exec(db,"BEGIN IMMEDIATE");} ~Tx(){if(!ok){char* e=nullptr;sqlite3_exec(db,"ROLLBACK",nullptr,nullptr,&e);sqlite3_free(e);}} void commit(){exec(db,"COMMIT");ok=true;} private:sqlite3* db;bool ok=false;};
std::string bytes(sqlite3_stmt* s,int i){auto p=static_cast<const char*>(sqlite3_column_blob(s,i));int n=sqlite3_column_bytes(s,i);if(!p||n<0)throw std::runtime_error("SQLite runtime store has null canonical bytes");return {p,static_cast<size_t>(n)};}
std::string text(sqlite3_stmt* s,int i){auto p=reinterpret_cast<const char*>(sqlite3_column_text(s,i));int n=sqlite3_column_bytes(s,i);if(!p||n<0)throw std::runtime_error("SQLite runtime store has null text");return {p,static_cast<size_t>(n)};}
void open(sqlite3*& db, const std::string& path) {
    if (path.empty()) throw std::invalid_argument("SQLite runtime store path must not be empty");
    if (sqlite3_open_v2(path.c_str(), &db,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                        nullptr) != SQLITE_OK) {
        fail(db, "open");
    }
    try {
        // The busy timeout comes first, and the WAL switch retries a
        // concurrent first open of the same file (see sqlite_wal.h).
        exec(db, "PRAGMA busy_timeout=5000");
        if (neograph::detail::sqlite_enable_wal(db, std::chrono::milliseconds(5000)) != SQLITE_OK)
            fail(db, "journal mode");
        exec(db, "PRAGMA synchronous=FULL");
        if (std::string fk_error;
            !neograph::detail::sqlite_enable_and_verify_foreign_keys(db, &fk_error)) {
            throw std::runtime_error("SQLite runtime store: " + fk_error);
        }
        Tx tx(db);
        exec(db, "CREATE TABLE IF NOT EXISTS ng_runtime_store_schema(version INTEGER NOT NULL)");
        // The statement ends before the migration: SQLite refuses to drop a table
        // while a statement of the connection is still open.
        const auto version = [&] {
            Stmt v(db, "SELECT version FROM ng_runtime_store_schema");
            return v.row() ? sqlite3_column_int(v.get(), 0) : 0;
        }();
        if (version > 3) {
            throw std::runtime_error("SQLite runtime store schema is newer than this library");
        }
        exec(db, "CREATE TABLE IF NOT EXISTS ng_runtime_history(owner_id TEXT NOT NULL,feed_id TEXT NOT NULL,sequence INTEGER NOT NULL,record_id TEXT NOT NULL,canonical BLOB NOT NULL,PRIMARY KEY(owner_id,feed_id,sequence))");
        exec(db, "CREATE UNIQUE INDEX IF NOT EXISTS ng_runtime_history_identity ON ng_runtime_history(owner_id,feed_id,record_id)");
        exec(db, "CREATE UNIQUE INDEX IF NOT EXISTS ng_runtime_history_message_identity ON ng_runtime_history(owner_id,feed_id,json_extract(CAST(canonical AS TEXT),'$.message_id'))");
        exec(db, "CREATE TABLE IF NOT EXISTS ng_runtime_artifacts(owner_id TEXT NOT NULL,artifact_id TEXT NOT NULL,canonical BLOB NOT NULL,PRIMARY KEY(owner_id,artifact_id))");
        exec(db, "CREATE TABLE IF NOT EXISTS ng_hook_outbox(invocation_id TEXT PRIMARY KEY NOT NULL,canonical BLOB NOT NULL,state INTEGER NOT NULL)");
        exec(db, "CREATE INDEX IF NOT EXISTS ng_hook_outbox_state ON ng_hook_outbox(state)");
        if (version == 1) {
            exec(db, "CREATE TABLE ng_provider_receipts_v2(owner_scope TEXT NOT NULL,dispatch_id TEXT NOT NULL,canonical BLOB NOT NULL,PRIMARY KEY(owner_scope,dispatch_id))");
            exec(db, "INSERT INTO ng_provider_receipts_v2 SELECT '',dispatch_id,canonical FROM ng_provider_receipts");
            exec(db, "DROP TABLE ng_provider_receipts");
            exec(db, "ALTER TABLE ng_provider_receipts_v2 RENAME TO ng_provider_receipts");
            exec(db, "UPDATE ng_runtime_store_schema SET version=2");
        } else {
            exec(db, "CREATE TABLE IF NOT EXISTS ng_provider_receipts(owner_scope TEXT NOT NULL,dispatch_id TEXT NOT NULL,canonical BLOB NOT NULL,PRIMARY KEY(owner_scope,dispatch_id))");
            if (!version) exec(db, "INSERT INTO ng_runtime_store_schema VALUES(2)");
        }
        exec(db, "CREATE TABLE IF NOT EXISTS ng_provider_outcomes(owner_scope TEXT NOT NULL,dispatch_id TEXT NOT NULL,canonical BLOB NOT NULL,state INTEGER NOT NULL,PRIMARY KEY(owner_scope,dispatch_id),FOREIGN KEY(owner_scope,dispatch_id) REFERENCES ng_provider_receipts(owner_scope,dispatch_id))");
        if (version < 3) exec(db, "UPDATE ng_runtime_store_schema SET version=3");
        tx.commit();
    } catch (...) {
        sqlite3_close_v2(db);
        db = nullptr;
        throw;
    }
}
void validate_owner(std::string_view owner){if(owner.empty()||owner.size()>InMemoryContextStore::MAX_OWNER_ID_BYTES)throw std::invalid_argument("Context store owner_id is invalid");detail::validate_token(owner,"Context store owner_id");}
void validate_receipt_owner(std::string_view owner){if(!owner.empty())validate_owner(owner);}
void validate_feed(const ContextStoreFeed& f){validate_owner(f.owner_id);if(f.feed_id.empty()||f.feed_id.size()>InMemoryContextStore::MAX_FEED_ID_BYTES)throw std::invalid_argument("Context store feed_id is invalid");detail::validate_token(f.feed_id,"Context store feed_id");}
constexpr std::string_view kHistoryPrefix="NeoGraph Context history range v1", kHistoryDomain="context-history-range-jsonl/v1", kHistoryReference="context-history-range-reference/v1";
std::string digest(std::string_view s){return detail::sha256_identity(kHistoryPrefix,kHistoryDomain,s);} std::string uri(const ContextHistoryRange& r){return "neograph://context/history/"+detail::sha256_identity(kHistoryPrefix,kHistoryReference,detail::canonical_json_bytes(json{{"owner_id",r.owner_id},{"feed_id",r.feed_id},{"from_sequence",r.from_sequence},{"through_sequence",r.through_sequence},{"digest",r.digest}})).substr(7);}
bool terminal(HookExecutionState s){return s==HookExecutionState::Succeeded||s==HookExecutionState::TimedOut||s==HookExecutionState::ReconciliationRequired||s==HookExecutionState::Cancelled;}
// A failed attempt with none left is final and stays `failed`; only an elapsed
// deadline makes an invocation `timed_out` (as InMemoryHookJournal).
bool settled(const HookOutboxEntryData& d){return terminal(d.state)||(d.state==HookExecutionState::Failed&&d.attempt_count>=d.max_attempts);}
HookOutboxEntry checked_hook(std::string_view id,sqlite3_int64 state,std::string_view canonical){auto entry=HookOutboxEntry::parse(canonical);if(entry.data().invocation.id()!=id||entry.data().state!=static_cast<HookExecutionState>(state))throw std::runtime_error("SQLite hook entry key or state mismatches canonical data");return entry;}
std::optional<HookOutboxEntry> hook(sqlite3* db,std::string_view id){Stmt s(db,"SELECT canonical,state FROM ng_hook_outbox WHERE invocation_id=?1");s.text(1,id);if(!s.row())return std::nullopt;auto canonical=bytes(s.get(),0);return checked_hook(id,sqlite3_column_int64(s.get(),1),canonical);}
void save_hook(sqlite3* db,const HookOutboxEntry& e){Stmt s(db,"UPDATE ng_hook_outbox SET canonical=?2,state=?3 WHERE invocation_id=?1");s.text(1,e.data().invocation.id());s.text(2,e.serialize_canonical());s.i64(3,static_cast<unsigned>(e.data().state));s.done();if(sqlite3_changes(db)!=1)throw std::runtime_error("SQLite hook entry disappeared during update");}
}
struct SQLiteContextStore::Impl {
    Impl(std::string path, std::shared_ptr<sp::NativeArchive> archive_)
        : archive(std::move(archive_)) { open(db, path); }
    ~Impl() { if (db) sqlite3_close_v2(db); }
    // Every operation passes here on its way to the connection: the copy that a child made by fork inherited refuses
    // it before the lock is taken.
    [[nodiscard]] std::lock_guard<std::mutex> enter() const {
        opened.check("SQLiteContextStore");
        return std::lock_guard<std::mutex>(mu);
    }
    RuntimeHistoryRecord decode(std::string_view bytes, std::string_view owner) const {
        if (archive && archive->owner_scope() != owner)
            throw std::invalid_argument("Context native archive owner mismatch");
        return RuntimeHistoryRecord::parse(bytes, archive, owner);
    }
    // First, so that it is recorded before the connection is opened.
    detail::OpenedInProcess opened;
    sqlite3* db = nullptr;
    std::shared_ptr<sp::NativeArchive> archive;
    mutable std::mutex mu;
};
SQLiteContextStore::SQLiteContextStore(std::string path, std::shared_ptr<sp::NativeArchive> archive)
    : impl_(std::make_unique<Impl>(std::move(path), std::move(archive))) {}
SQLiteContextStore::~SQLiteContextStore() { detail::release_if_inherited(impl_); }
SQLiteContextStore::SQLiteContextStore(SQLiteContextStore&&) noexcept = default;
SQLiteContextStore& SQLiteContextStore::operator=(SQLiteContextStore&& other) noexcept {
    if (this != &other) {
        detail::release_if_inherited(impl_);
        impl_ = std::move(other.impl_);
    }
    return *this;
}
#ifdef NEOGRAPH_TESTING
sqlite3* SQLiteContextStore::connection_for_testing() const noexcept { return impl_->db; }
#endif

ContextStoreAppendResult SQLiteContextStore::append_history(
    const ContextStoreFeed& feed, const RuntimeHistoryRecord& record,
    const std::optional<std::string>& expected) {
    validate_feed(feed);
    if (record.feed_id() != feed.feed_id)
        throw std::invalid_argument("record does not belong to feed");
    if (expected && !detail::is_sha256_identity(*expected))
        throw std::invalid_argument("invalid expected head");
    if (impl_->archive && impl_->archive->owner_scope() != feed.owner_id)
        throw std::invalid_argument("Context native archive owner mismatch");
    if (record.serialize_canonical().size() > InMemoryContextStore::MAX_RECORD_BYTES)
        throw std::invalid_argument("record too large");
    const auto lock = impl_->enter();
    Tx tx(impl_->db);
    Stmt old(impl_->db, "SELECT canonical FROM ng_runtime_history WHERE owner_id=?1 AND feed_id=?2 AND sequence=?3");
    old.text(1, feed.owner_id); old.text(2, feed.feed_id); old.i64(3, record.sequence());
    if (old.row()) {
        const auto parsed = impl_->decode(bytes(old.get(), 0), feed.owner_id);
        if (parsed.feed_id() != feed.feed_id || parsed.sequence() != record.sequence())
            throw std::runtime_error("corrupt history record metadata");
        const bool same = parsed.id() == record.id();
        tx.commit();
        return same ? ContextStoreAppendResult::AlreadyPresent : ContextStoreAppendResult::Conflict;
    }
    Stmt duplicate(impl_->db, "SELECT sequence,record_id,canonical FROM ng_runtime_history WHERE owner_id=?1 AND feed_id=?2 AND json_extract(CAST(canonical AS TEXT),'$.message_id')=?3");
    duplicate.text(1, feed.owner_id); duplicate.text(2, feed.feed_id); duplicate.text(3, record.message_id());
    if (duplicate.row()) {
        const auto sequence = sqlite3_column_int64(duplicate.get(), 0);
        const auto parsed = impl_->decode(bytes(duplicate.get(), 2), feed.owner_id);
        if (sequence < 1 || parsed.feed_id() != feed.feed_id ||
            parsed.sequence() != static_cast<std::uint64_t>(sequence) ||
            parsed.id() != text(duplicate.get(), 1) || parsed.message_id() != record.message_id())
            throw std::runtime_error("corrupt history message identity index");
        tx.commit();
        return ContextStoreAppendResult::Conflict;
    }
    Stmt head(impl_->db, "SELECT sequence,record_id,canonical FROM ng_runtime_history WHERE owner_id=?1 AND feed_id=?2 ORDER BY sequence DESC LIMIT 1");
    head.text(1, feed.owner_id); head.text(2, feed.feed_id);
    std::uint64_t sequence = 0;
    std::string id;
    if (head.row()) {
        const auto n = sqlite3_column_int64(head.get(), 0);
        if (n < 1) throw std::runtime_error("corrupt history sequence");
        sequence = static_cast<std::uint64_t>(n);
        id = text(head.get(), 1);
        const auto parsed = impl_->decode(bytes(head.get(), 2), feed.owner_id);
        if (parsed.feed_id() != feed.feed_id || parsed.sequence() != sequence || parsed.id() != id)
            throw std::runtime_error("corrupt history head");
    }
    if (record.sequence() != sequence + 1 || (expected ? *expected : "") != id ||
        (record.sequence() == 1 ? record.predecessor_id().has_value() :
         !record.predecessor_id() || *record.predecessor_id() != id)) {
        tx.commit();
        return ContextStoreAppendResult::Conflict;
    }
    const auto canonical = record.serialize_canonical(impl_->archive, feed.owner_id);
    if (canonical.size() > InMemoryContextStore::MAX_RECORD_BYTES)
        throw std::invalid_argument("record too large");
    Stmt put(impl_->db, "INSERT INTO ng_runtime_history VALUES(?1,?2,?3,?4,?5)");
    put.text(1, feed.owner_id); put.text(2, feed.feed_id); put.i64(3, record.sequence());
    put.text(4, record.id()); put.text(5, canonical); put.done();
    tx.commit();
    return ContextStoreAppendResult::Appended;
}

ContextStoreHead SQLiteContextStore::history_head(const ContextStoreFeed& feed) const {
    validate_feed(feed);
    const auto lock = impl_->enter();
    Stmt row(impl_->db, "SELECT sequence,record_id,canonical FROM ng_runtime_history WHERE owner_id=?1 AND feed_id=?2 ORDER BY sequence DESC LIMIT 1");
    row.text(1, feed.owner_id); row.text(2, feed.feed_id);
    if (!row.row()) return {};
    const auto sequence = sqlite3_column_int64(row.get(), 0);
    const auto id = text(row.get(), 1);
    const auto parsed = impl_->decode(bytes(row.get(), 2), feed.owner_id);
    if (sequence < 1 || parsed.feed_id() != feed.feed_id ||
        parsed.sequence() != static_cast<std::uint64_t>(sequence) || parsed.id() != id)
        throw std::runtime_error("corrupt history head");
    return {static_cast<std::uint64_t>(sequence), id};
}

std::optional<RuntimeHistoryRecord> SQLiteContextStore::history_record_by_message_id(
    const ContextStoreFeed& feed, std::string_view message_id) const {
    validate_feed(feed);
    if (message_id.empty() || message_id.size() > 512)
        throw std::invalid_argument("Context history message id is invalid");
    detail::validate_token(message_id, "Context history message id");
    const auto lock = impl_->enter();
    Stmt row(impl_->db, "SELECT sequence,record_id,canonical FROM ng_runtime_history WHERE owner_id=?1 AND feed_id=?2 AND json_extract(CAST(canonical AS TEXT),'$.message_id')=?3");
    row.text(1, feed.owner_id); row.text(2, feed.feed_id); row.text(3, message_id);
    if (!row.row()) return std::nullopt;
    const auto sequence = sqlite3_column_int64(row.get(), 0);
    auto parsed = impl_->decode(bytes(row.get(), 2), feed.owner_id);
    if (sequence < 1 || parsed.feed_id() != feed.feed_id ||
        parsed.sequence() != static_cast<std::uint64_t>(sequence) ||
        parsed.id() != text(row.get(), 1) || parsed.message_id() != message_id)
        throw std::runtime_error("corrupt history message identity index");
    if (row.row()) throw std::runtime_error("history message identity is not unique");
    return parsed;
}

ContextHistoryRange SQLiteContextStore::snapshot_history(
    const ContextStoreFeed& feed, std::uint64_t from, std::uint64_t through) const {
    validate_feed(feed);
    if (!from || through < from || through - from >= InMemoryContextStore::MAX_RANGE_RECORDS)
        throw std::invalid_argument("invalid range");
    const auto lock = impl_->enter();
    Stmt row(impl_->db, "SELECT sequence,record_id,canonical FROM ng_runtime_history WHERE owner_id=?1 AND feed_id=?2 AND sequence>=?3 AND sequence<=?4 ORDER BY sequence");
    row.text(1, feed.owner_id); row.text(2, feed.feed_id); row.i64(3, from); row.i64(4, through);
    std::string jsonl;
    auto expected = from;
    while (row.row()) {
        if (sqlite3_column_int64(row.get(), 0) != static_cast<sqlite3_int64>(expected))
            throw std::out_of_range("range is not present");
        const auto canonical = bytes(row.get(), 2);
        const auto parsed = impl_->decode(canonical, feed.owner_id);
        if (parsed.feed_id() != feed.feed_id || parsed.sequence() != expected ||
            parsed.id() != text(row.get(), 1))
            throw std::runtime_error("corrupt history snapshot");
        if (canonical.size() + (jsonl.empty() ? 0u : 1u) >
            InMemoryContextStore::MAX_RANGE_BYTES - jsonl.size())
            throw std::invalid_argument("range too large");
        if (!jsonl.empty()) jsonl.push_back('\n');
        jsonl += canonical;
        ++expected;
    }
    if (expected - 1 != through) throw std::out_of_range("range is not present");
    ContextHistoryRange range{feed.owner_id, feed.feed_id, from, through, digest(jsonl), {}};
    range.artifact_uri = uri(range);
    return range;
}

std::vector<RuntimeHistoryRecord> SQLiteContextStore::hydrate_records(
    const ContextHistoryRange& range) const {
    validate_feed({range.owner_id, range.feed_id});
    if (!range.from_sequence || range.through_sequence < range.from_sequence ||
        range.through_sequence - range.from_sequence >= InMemoryContextStore::MAX_RANGE_RECORDS ||
        !detail::is_sha256_identity(range.digest) || range.artifact_uri != uri(range))
        throw std::invalid_argument("invalid range");
    const auto lock = impl_->enter();
    std::optional<std::string> predecessor;
    if (range.from_sequence > 1) {
        Stmt previous(impl_->db, "SELECT canonical FROM ng_runtime_history WHERE owner_id=?1 AND feed_id=?2 AND sequence=?3");
        previous.text(1, range.owner_id); previous.text(2, range.feed_id); previous.i64(3, range.from_sequence - 1);
        if (!previous.row()) throw std::invalid_argument("broken history chain");
        const auto parsed = impl_->decode(bytes(previous.get(), 0), range.owner_id);
        if (parsed.feed_id() != range.feed_id || parsed.sequence() != range.from_sequence - 1)
            throw std::invalid_argument("broken history chain");
        predecessor = parsed.id();
    }
    Stmt row(impl_->db, "SELECT sequence,canonical FROM ng_runtime_history WHERE owner_id=?1 AND feed_id=?2 AND sequence>=?3 AND sequence<=?4 ORDER BY sequence");
    row.text(1, range.owner_id); row.text(2, range.feed_id);
    row.i64(3, range.from_sequence); row.i64(4, range.through_sequence);
    std::string jsonl;
    std::vector<RuntimeHistoryRecord> records;
    records.reserve(range.through_sequence - range.from_sequence + 1);
    for (auto sequence = range.from_sequence; sequence <= range.through_sequence; ++sequence) {
        if (!row.row() || sqlite3_column_int64(row.get(), 0) != static_cast<sqlite3_int64>(sequence))
            throw std::invalid_argument("broken history chain");
        const auto canonical = bytes(row.get(), 1);
        auto record = impl_->decode(canonical, range.owner_id);
        if (record.feed_id() != range.feed_id || record.sequence() != sequence ||
            (sequence == 1 ? record.predecessor_id().has_value() :
             !record.predecessor_id() || !predecessor || *record.predecessor_id() != *predecessor))
            throw std::invalid_argument("broken history chain");
        predecessor = record.id();
        if (canonical.size() + (jsonl.empty() ? 0u : 1u) >
            InMemoryContextStore::MAX_RANGE_BYTES - jsonl.size())
            throw std::invalid_argument("range too large");
        if (!jsonl.empty()) jsonl.push_back('\n');
        jsonl += canonical;
        records.push_back(std::move(record));
    }
    if (digest(jsonl) != range.digest) throw std::invalid_argument("range digest mismatch");
    return records;
}

std::string SQLiteContextStore::hydrate_history(const ContextHistoryRange& range) const {
    const auto records = hydrate_records(range);
    std::string jsonl;
    for (const auto& record : records) {
        if (!jsonl.empty()) jsonl.push_back('\n');
        jsonl += record.serialize_canonical();
    }
    return jsonl;
}
ContextArtifactPutResult SQLiteContextStore::put_artifact(std::string_view owner,const ContextArtifact& a){validate_owner(owner);auto b=a.serialize_canonical();if(b.size()>InMemoryContextStore::MAX_ARTIFACT_BYTES)throw std::invalid_argument("artifact too large");const auto l = impl_->enter();Tx tx(impl_->db);Stmt s(impl_->db,"SELECT canonical FROM ng_runtime_artifacts WHERE owner_id=?1 AND artifact_id=?2");s.text(1,owner);s.text(2,a.id());if(s.row()){auto result=bytes(s.get(),0)==b?ContextArtifactPutResult::AlreadyPresent:ContextArtifactPutResult::Conflict;tx.commit();return result;}Stmt p(impl_->db,"INSERT INTO ng_runtime_artifacts VALUES(?1,?2,?3)");p.text(1,owner);p.text(2,a.id());p.text(3,b);p.done();tx.commit();return ContextArtifactPutResult::Stored;}
std::optional<ContextArtifact> SQLiteContextStore::get_artifact(std::string_view owner,std::string_view id)const{validate_owner(owner);if(!detail::is_sha256_identity(id))throw std::invalid_argument("invalid artifact id");const auto l = impl_->enter();Stmt s(impl_->db,"SELECT canonical FROM ng_runtime_artifacts WHERE owner_id=?1 AND artifact_id=?2");s.text(1,owner);s.text(2,id);if(!s.row())return{};return ContextArtifact::parse(bytes(s.get(),0));}

struct SQLiteHookJournal::Impl {
    explicit Impl(std::string p) { open(db, p); }
    ~Impl() { if (db) sqlite3_close_v2(db); }
    // Every operation passes here on its way to the connection: the copy that a child made by fork inherited refuses
    // it before the lock is taken.
    [[nodiscard]] std::lock_guard<std::mutex> enter() const {
        opened.check("SQLiteHookJournal");
        return std::lock_guard<std::mutex>(mu);
    }
    // First, so that it is recorded before the connection is opened.
    detail::OpenedInProcess opened;
    sqlite3* db = nullptr;
    mutable std::mutex mu;
};
SQLiteHookJournal::SQLiteHookJournal(std::string p):impl_(std::make_unique<Impl>(std::move(p))){}
SQLiteHookJournal::~SQLiteHookJournal() { detail::release_if_inherited(impl_); }
SQLiteHookJournal::SQLiteHookJournal(SQLiteHookJournal&&) noexcept=default;
SQLiteHookJournal& SQLiteHookJournal::operator=(SQLiteHookJournal&& other) noexcept {
    if (this != &other) {
        detail::release_if_inherited(impl_);
        impl_ = std::move(other.impl_);
    }
    return *this;
}
#ifdef NEOGRAPH_TESTING
sqlite3* SQLiteHookJournal::connection_for_testing() const noexcept { return impl_->db; }
#endif
HookOutboxEntry SQLiteHookJournal::enqueue(HookInvocation i,RuntimeEvent e,std::uint32_t max,Clock::time_point deadline){auto candidate=HookOutboxEntry::create({std::move(i),std::move(e),HookExecutionState::Triggered,0,max,deadline});const auto l = impl_->enter();Tx tx(impl_->db);auto existing=hook(impl_->db,candidate.data().invocation.id());if(existing){if(existing->data().invocation.serialize_canonical()!=candidate.data().invocation.serialize_canonical()||existing->data().event.serialize_canonical()!=candidate.data().event.serialize_canonical()||existing->data().max_attempts!=max||existing->data().deadline!=deadline)throw std::invalid_argument("logical hook invocation enqueue conflict");tx.commit();return *existing;}Stmt s(impl_->db,"INSERT INTO ng_hook_outbox VALUES(?1,?2,?3)");s.text(1,candidate.data().invocation.id());s.text(2,candidate.serialize_canonical());s.i64(3,static_cast<unsigned>(candidate.data().state));s.done();tx.commit();return candidate;}
HookOutboxEntry SQLiteHookJournal::publish(std::string_view id){const auto l = impl_->enter();Tx tx(impl_->db);auto e=hook(impl_->db,id);if(!e)throw std::out_of_range("hook invocation is not enqueued");if(e->data().state==HookExecutionState::Triggered){auto d=e->data();d.state=HookExecutionState::Pending;*e=HookOutboxEntry::create(std::move(d));save_hook(impl_->db,*e);}tx.commit();return *e;}
std::optional<HookLease> SQLiteHookJournal::claim(std::string_view id,std::string_view worker,Clock::time_point now,std::chrono::milliseconds duration){if(worker.empty()||duration<=std::chrono::milliseconds::zero())throw std::invalid_argument("invalid hook claim");const auto l = impl_->enter();Tx tx(impl_->db);auto e=hook(impl_->db,id);if(!e){tx.commit();return{};}auto d=e->data();if(d.deadline<=now&&!settled(d)){d.state=HookExecutionState::TimedOut;d.lease_expires_at={};*e=HookOutboxEntry::create(std::move(d));save_hook(impl_->db,*e);tx.commit();return{};}if(d.state==HookExecutionState::Dispatched&&d.lease_expires_at<=now){d.lease_expires_at={};if(d.invocation.data().idempotency==HookIdempotency::NonIdempotent){d.state=HookExecutionState::ReconciliationRequired;d.receipt=HookExecutionReceipt::create({d.invocation.id(),d.attempt_count,HookExecutionState::ReconciliationRequired,{},"non-idempotent dispatched lease expired; external outcome is unknown"});*e=HookOutboxEntry::create(std::move(d));save_hook(impl_->db,*e);tx.commit();return{};}d.state=HookExecutionState::Failed;d.receipt=HookExecutionReceipt::create({d.invocation.id(),d.attempt_count,HookExecutionState::Failed,{},"idempotent dispatched lease expired"});*e=HookOutboxEntry::create(std::move(d));save_hook(impl_->db,*e);d=e->data();}if(d.state!=HookExecutionState::Pending&&!(d.state==HookExecutionState::Failed&&d.attempt_count<d.max_attempts)){tx.commit();return{};}if(d.attempt_count>=d.max_attempts){d.state=HookExecutionState::TimedOut;*e=HookOutboxEntry::create(std::move(d));save_hook(impl_->db,*e);tx.commit();return{};}d.state=HookExecutionState::Dispatched;++d.attempt_count;++d.fencing_token;d.receipt.reset();d.lease_expires_at=std::min(d.deadline,now+duration);*e=HookOutboxEntry::create(std::move(d));save_hook(impl_->db,*e);tx.commit();return HookLease{*e,e->data().fencing_token};}
std::optional<HookOutboxEntry> SQLiteHookJournal::settle(std::string_view id,std::uint64_t fence,HookExecutionReceipt receipt,Clock::time_point now){const auto l = impl_->enter();Tx tx(impl_->db);auto e=hook(impl_->db,id);if(!e){tx.commit();return{};}auto d=e->data();if(d.state!=HookExecutionState::Dispatched||d.fencing_token!=fence||d.lease_expires_at<now||receipt.data().invocation_id!=id||receipt.data().attempt!=d.attempt_count){tx.commit();return{};}d.receipt=std::move(receipt);d.state=d.receipt->data().state;d.lease_expires_at={};*e=HookOutboxEntry::create(std::move(d));save_hook(impl_->db,*e);tx.commit();return e;}
std::optional<HookOutboxEntry> SQLiteHookJournal::reconcile(std::string_view id,HookExecutionState expected,std::string_view head,std::uint64_t fence,HookExecutionReceipt known){const auto l = impl_->enter();Tx tx(impl_->db);auto e=hook(impl_->db,id);if(!e||e->data().state!=expected||e->id()!=head||e->data().fencing_token!=fence||expected!=HookExecutionState::ReconciliationRequired||!known.data().external_effect.outcome_known||known.data().invocation_id!=id||known.data().attempt!=e->data().attempt_count||(known.data().state!=HookExecutionState::Succeeded&&known.data().state!=HookExecutionState::Failed)){tx.commit();return{};}auto d=e->data();d.state=known.data().state;d.receipt=std::move(known);*e=HookOutboxEntry::create(std::move(d));save_hook(impl_->db,*e);tx.commit();return e;}
std::optional<HookOutboxEntry> SQLiteHookJournal::get(std::string_view id)const{const auto l = impl_->enter();return hook(impl_->db,id);}
std::vector<HookOutboxEntry> SQLiteHookJournal::pending()const{const auto l = impl_->enter();Stmt s(impl_->db,"SELECT invocation_id,canonical,state FROM ng_hook_outbox");std::vector<HookOutboxEntry> out;while(s.row()){auto id=text(s.get(),0);auto canonical=bytes(s.get(),1);auto entry=checked_hook(id,sqlite3_column_int64(s.get(),2),canonical);if(!settled(entry.data()))out.push_back(std::move(entry));}return out;}
std::vector<HookOutboxEntry> SQLiteHookJournal::reconciliation_required()const{const auto l = impl_->enter();Stmt s(impl_->db,"SELECT invocation_id,canonical,state FROM ng_hook_outbox");std::vector<HookOutboxEntry> out;while(s.row()){auto id=text(s.get(),0);auto canonical=bytes(s.get(),1);auto entry=checked_hook(id,sqlite3_column_int64(s.get(),2),canonical);if(entry.data().state==HookExecutionState::ReconciliationRequired)out.push_back(std::move(entry));}return out;}

struct SQLiteProviderDispatchReceiptStore::Impl {
    explicit Impl(std::string p) { open(db, p); }
    ~Impl() { if (db) sqlite3_close_v2(db); }
    // Every operation passes here on its way to the connection: the copy that a child made by fork inherited refuses
    // it before the lock is taken.
    [[nodiscard]] std::lock_guard<std::mutex> enter() const {
        opened.check("SQLiteProviderDispatchReceiptStore");
        return std::lock_guard<std::mutex>(mu);
    }
    // First, so that it is recorded before the connection is opened.
    detail::OpenedInProcess opened;
    sqlite3* db = nullptr;
    mutable std::mutex mu;
};
SQLiteProviderDispatchReceiptStore::SQLiteProviderDispatchReceiptStore(std::string p):impl_(std::make_unique<Impl>(std::move(p))){}
SQLiteProviderDispatchReceiptStore::~SQLiteProviderDispatchReceiptStore() { detail::release_if_inherited(impl_); }
SQLiteProviderDispatchReceiptStore::SQLiteProviderDispatchReceiptStore(SQLiteProviderDispatchReceiptStore&&) noexcept=default;
SQLiteProviderDispatchReceiptStore& SQLiteProviderDispatchReceiptStore::operator=(SQLiteProviderDispatchReceiptStore&& other) noexcept {
    if (this != &other) {
        detail::release_if_inherited(impl_);
        impl_ = std::move(other.impl_);
    }
    return *this;
}
#ifdef NEOGRAPH_TESTING
sqlite3* SQLiteProviderDispatchReceiptStore::connection_for_testing() const noexcept { return impl_->db; }
#endif
ProviderDispatchReceiptPutResult SQLiteProviderDispatchReceiptStore::persist(const ProviderDispatchReceipt& r){return persist({},r);}
ProviderDispatchReceiptPutResult SQLiteProviderDispatchReceiptStore::persist(std::string_view owner,const ProviderDispatchReceipt& r){validate_receipt_owner(owner);auto b=r.serialize_canonical();const auto l = impl_->enter();Tx tx(impl_->db);Stmt s(impl_->db,"SELECT canonical FROM ng_provider_receipts WHERE owner_scope=?1 AND dispatch_id=?2");s.text(1,owner);s.text(2,r.dispatch_id());if(s.row()){const auto stored=bytes(s.get(),0);if(ProviderDispatchReceipt::parse(stored).dispatch_id()!=r.dispatch_id())throw std::runtime_error("SQLite provider receipt dispatch identity mismatch");auto result=stored==b?ProviderDispatchReceiptPutResult::AlreadyPresent:ProviderDispatchReceiptPutResult::Conflict;tx.commit();return result;}Stmt p(impl_->db,"INSERT INTO ng_provider_receipts VALUES(?1,?2,?3)");p.text(1,owner);p.text(2,r.dispatch_id());p.text(3,b);p.done();tx.commit();return ProviderDispatchReceiptPutResult::Stored;}
ProviderDispatchState SQLiteProviderDispatchReceiptStore::state(std::string_view id)const{return state({},id);}
ProviderDispatchState SQLiteProviderDispatchReceiptStore::state(
    std::string_view owner, std::string_view id) const {
    validate_receipt_owner(owner);
    const auto l = impl_->enter();
    Stmt terminal(impl_->db,
                  "SELECT canonical,state FROM ng_provider_outcomes WHERE owner_scope=?1 AND dispatch_id=?2");
    terminal.text(1, owner);
    terminal.text(2, id);
    if (terminal.row()) {
        const auto parsed = ProviderDispatchOutcomeReceipt::parse(bytes(terminal.get(), 0));
        const auto stored_state = static_cast<ProviderDispatchState>(
            sqlite3_column_int64(terminal.get(), 1));
        if (parsed.dispatch_id() != id || parsed.state() != stored_state) {
            throw std::runtime_error("SQLite provider outcome identity or state mismatch");
        }
        Stmt admitted(impl_->db,
                      "SELECT canonical FROM ng_provider_receipts WHERE owner_scope=?1 AND dispatch_id=?2");
        admitted.text(1, owner);
        admitted.text(2, id);
        if (!admitted.row() ||
            ProviderDispatchReceipt::parse(bytes(admitted.get(), 0)).id() !=
                parsed.dispatch_receipt_id()) {
            throw std::runtime_error(
                "SQLite provider outcome does not bind its admitted dispatch");
        }
        return stored_state;
    }
    Stmt pending(impl_->db,
                 "SELECT canonical FROM ng_provider_receipts WHERE owner_scope=?1 AND dispatch_id=?2");
    pending.text(1, owner);
    pending.text(2, id);
    if (!pending.row()) return ProviderDispatchState::Missing;
    auto receipt = ProviderDispatchReceipt::parse(bytes(pending.get(), 0));
    if (receipt.dispatch_id() != id) {
        throw std::runtime_error("SQLite provider receipt dispatch identity mismatch");
    }
    return ProviderDispatchState::AdmittedPending;
}

ProviderDispatchOutcomePutResult SQLiteProviderDispatchReceiptStore::settle(
    std::string_view owner, const ProviderDispatchOutcomeReceipt& outcome_receipt) {
    validate_receipt_owner(owner);
    const auto canonical = outcome_receipt.serialize_canonical();
    const auto l = impl_->enter();
    Tx tx(impl_->db);
    Stmt pending(impl_->db,
                 "SELECT canonical FROM ng_provider_receipts WHERE owner_scope=?1 AND dispatch_id=?2");
    pending.text(1, owner);
    pending.text(2, outcome_receipt.dispatch_id());
    if (!pending.row()) {
        tx.commit();
        return ProviderDispatchOutcomePutResult::MissingDispatch;
    }
    const auto dispatch = ProviderDispatchReceipt::parse(bytes(pending.get(), 0));
    if (dispatch.id() != outcome_receipt.dispatch_receipt_id()) {
        tx.commit();
        return ProviderDispatchOutcomePutResult::Conflict;
    }
    Stmt existing(impl_->db,
                  "SELECT canonical FROM ng_provider_outcomes WHERE owner_scope=?1 AND dispatch_id=?2");
    existing.text(1, owner);
    existing.text(2, outcome_receipt.dispatch_id());
    if (existing.row()) {
        const auto result = bytes(existing.get(), 0) == canonical
                                ? ProviderDispatchOutcomePutResult::AlreadyPresent
                                : ProviderDispatchOutcomePutResult::Conflict;
        tx.commit();
        return result;
    }
    Stmt insert(impl_->db,
                "INSERT INTO ng_provider_outcomes VALUES(?1,?2,?3,?4)");
    insert.text(1, owner);
    insert.text(2, outcome_receipt.dispatch_id());
    insert.text(3, canonical);
    insert.i64(4, static_cast<unsigned>(outcome_receipt.state()));
    insert.done();
    tx.commit();
    return ProviderDispatchOutcomePutResult::Stored;
}

std::optional<ProviderDispatchOutcomeReceipt>
SQLiteProviderDispatchReceiptStore::outcome(
    std::string_view owner, std::string_view id) const {
    validate_receipt_owner(owner);
    const auto l = impl_->enter();
    Stmt statement(impl_->db,
                   "SELECT canonical,state FROM ng_provider_outcomes WHERE owner_scope=?1 AND dispatch_id=?2");
    statement.text(1, owner);
    statement.text(2, id);
    if (!statement.row()) return std::nullopt;
    auto parsed = ProviderDispatchOutcomeReceipt::parse(bytes(statement.get(), 0));
    const auto stored_state = static_cast<ProviderDispatchState>(
        sqlite3_column_int64(statement.get(), 1));
    if (parsed.dispatch_id() != id || parsed.state() != stored_state) {
        throw std::runtime_error("SQLite provider outcome identity or state mismatch");
    }
    Stmt admitted(impl_->db,
                  "SELECT canonical FROM ng_provider_receipts WHERE owner_scope=?1 AND dispatch_id=?2");
    admitted.text(1, owner);
    admitted.text(2, id);
    if (!admitted.row() ||
        ProviderDispatchReceipt::parse(bytes(admitted.get(), 0)).id() !=
            parsed.dispatch_receipt_id()) {
        throw std::runtime_error(
            "SQLite provider outcome does not bind its admitted dispatch");
    }
    return parsed;
}
}  // namespace neograph
