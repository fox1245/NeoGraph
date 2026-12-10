#pragma once

#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace neograph::test::durability {

/// Thread-safe ordered log shared by `WalSyncLog` and effect/hook gates.
class EventLog {
public:
    void record(std::string event) {
        std::lock_guard lock(mutex_);
        events_.push_back(std::move(event));
    }

    std::vector<std::string> snapshot() const {
        std::lock_guard lock(mutex_);
        return events_;
    }

    void clear() {
        std::lock_guard lock(mutex_);
        events_.clear();
    }

    std::size_t count_exact(std::string_view event) const {
        std::lock_guard lock(mutex_);
        std::size_t n = 0;
        for (const auto& item : events_) {
            if (item == event) ++n;
        }
        return n;
    }

    std::size_t count_prefix(std::string_view prefix) const {
        std::lock_guard lock(mutex_);
        std::size_t n = 0;
        for (const auto& item : events_) {
            if (std::string_view(item).substr(0, prefix.size()) == prefix) ++n;
        }
        return n;
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::string> events_;
};

/// Scoped SQLite VFS wrapping both the main DB file and its `-wal` sidecar for a
/// configured database path.
///
/// Design invariants:
/// - Main DB handle clamps `iVersion = std::min(inner->pMethods->iVersion, 2)` and
///   forwards `xShm*` while intentionally omitting v3 `xFetch`/`xUnfetch`, so
///   SQLite cannot bypass `xWrite` through mmap.
/// - Every `xWrite` and `xTruncate` captures its reverse-order pre-image since
///   the file's last `xSync`. Calling `lose_unsynced()` (typically after
///   `enter_power_loss()` + closing connections so shutdown checkpoints cannot
///   rewrite files) restores every unsynced modification in reverse order and
///   unlinks `-shm`, forcing real SQLite WAL crash recovery on reopen.
class WalSyncLog {
public:
    enum class Role { Main, Wal };

    explicit WalSyncLog(EventLog* log = nullptr)
        : log_(log), parent_(sqlite3_vfs_find(nullptr)) {
        if (!parent_) throw std::runtime_error("WalSyncLog: default SQLite VFS is unavailable");
        static std::atomic<std::uint64_t> next{0};
        name_ = "ng-wal-sync-log-" + std::to_string(++next);
        vfs_ = *parent_;
        vfs_.pNext = nullptr;
        vfs_.zName = name_.c_str();
        vfs_.pAppData = this;
        vfs_.szOsFile = static_cast<int>(offset() + parent_->szOsFile);
        vfs_.xOpen = vfs_open;
        vfs_.xDelete = vfs_delete;
        vfs_.xAccess = vfs_access;
        vfs_.xFullPathname = vfs_full_path;
        vfs_.xDlOpen = vfs_dl_open;
        vfs_.xDlError = vfs_dl_error;
        vfs_.xDlSym = vfs_dl_sym;
        vfs_.xDlClose = vfs_dl_close;
        vfs_.xRandomness = vfs_randomness;
        vfs_.xSleep = vfs_sleep;
        vfs_.xCurrentTime = vfs_current_time;
        vfs_.xGetLastError = vfs_last_error;
        if (vfs_.iVersion >= 2) vfs_.xCurrentTimeInt64 = vfs_current_time_int64;
        if (vfs_.iVersion >= 3) {
            vfs_.xSetSystemCall = vfs_set_system_call;
            vfs_.xGetSystemCall = vfs_get_system_call;
            vfs_.xNextSystemCall = vfs_next_system_call;
        }
        if (sqlite3_vfs_register(&vfs_, 1) != SQLITE_OK) {
            throw std::runtime_error("WalSyncLog: failed to register scoped VFS");
        }
    }

    ~WalSyncLog() {
        sqlite3_vfs_unregister(&vfs_);
        sqlite3_vfs_register(parent_, 1);
    }

    WalSyncLog(const WalSyncLog&) = delete;
    WalSyncLog& operator=(const WalSyncLog&) = delete;

    void target(const std::filesystem::path& db_path) {
        std::lock_guard lock(state_.mutex);
        std::error_code ec;
        auto abs = std::filesystem::absolute(db_path, ec);
        const std::string base = (ec ? db_path : abs).lexically_normal().string();
        state_.main_path = base;
        state_.wal_path = base + "-wal";
        state_.shm_path = base + "-shm";
        state_.main_raw = db_path.string();
        state_.wal_raw = state_.main_raw + "-wal";
        state_.main_undo.clear();
        state_.wal_undo.clear();
        state_.power_loss_frozen.store(false, std::memory_order_release);
    }

    void set_event_log(EventLog* log) {
        std::lock_guard lock(state_.mutex);
        log_ = log;
    }

    /// Freeze writes/truncates/syncs/deletes on the target files to model an abrupt
    /// power cut before `~Store` closes SQLite handles (preventing clean shutdown
    /// checkpoints from flushing or deleting the WAL).
    void enter_power_loss() {
        std::lock_guard lock(state_.mutex);
        state_.power_loss_frozen.store(true, std::memory_order_release);
    }

    void exit_power_loss() {
        std::lock_guard lock(state_.mutex);
        state_.power_loss_frozen.store(false, std::memory_order_release);
    }

    void reset_counts() {
        std::lock_guard lock(state_.mutex);
        state_.main_syncs = 0;
        state_.wal_syncs = 0;
        state_.main_writes = 0;
        state_.wal_writes = 0;
    }

    std::uint64_t wal_syncs() const {
        std::lock_guard lock(state_.mutex);
        return state_.wal_syncs;
    }
    std::uint64_t main_syncs() const {
        std::lock_guard lock(state_.mutex);
        return state_.main_syncs;
    }
    std::uint64_t wal_writes() const {
        std::lock_guard lock(state_.mutex);
        return state_.wal_writes;
    }
    std::uint64_t main_writes() const {
        std::lock_guard lock(state_.mutex);
        return state_.main_writes;
    }
    std::size_t unsynced_wal_ops() const {
        std::lock_guard lock(state_.mutex);
        return state_.wal_undo.size();
    }
    std::size_t unsynced_main_ops() const {
        std::lock_guard lock(state_.mutex);
        return state_.main_undo.size();
    }

    /// Inject `SQLITE_IOERR_FSYNC` on subsequent WAL `xSync` calls (testing helper).
    void fail_wal_sync(bool enable) { fail_wal_sync_.store(enable, std::memory_order_release); }
    /// Fail the N-th WAL `xSync` (`0` disables countdown).
    void fail_wal_sync_after(std::uint64_t ok_syncs) {
        fail_after_wal_syncs_.store(ok_syncs, std::memory_order_release);
        wal_syncs_since_arm_.store(0, std::memory_order_release);
        fail_wal_sync_on_countdown_.store(true, std::memory_order_release);
    }
    void clear_sync_fault() {
        fail_wal_sync_.store(false, std::memory_order_release);
        fail_wal_sync_on_countdown_.store(false, std::memory_order_release);
    }

    /// Revert all writes/truncates since each file's last `xSync` in reverse order
    /// directly on disk, unlink stale `-shm`, and lift power-loss freeze so a fresh
    /// SQLite connection can perform crash recovery on the same path.
    void lose_unsynced(bool include_main = true, bool include_wal = true) {
        std::lock_guard lock(state_.mutex);
        if (include_wal) {
            revert_file_ops(state_.wal_path, state_.wal_undo);
            state_.wal_undo.clear();
        }
        if (include_main) {
            revert_file_ops(state_.main_path, state_.main_undo);
            state_.main_undo.clear();
        }
        if (!state_.shm_path.empty()) {
            std::error_code ec;
            std::filesystem::remove(state_.shm_path, ec);
        }
        state_.power_loss_frozen.store(false, std::memory_order_release);
    }

    /// Write a crashed copy of (main DB, -wal) to `dst_db_path` by reversing each
    /// file's pending unsynced operations on an in-memory copy, without mutating
    /// live open handles on the source DB.
    void snapshot_after_crash(const std::filesystem::path& dst_db_path) const {
        std::lock_guard lock(state_.mutex);
        auto abs_dst = std::filesystem::absolute(dst_db_path).lexically_normal();
        auto dst_wal = std::filesystem::path(abs_dst.string() + "-wal");
        auto dst_shm = std::filesystem::path(abs_dst.string() + "-shm");
        std::error_code ec;
        std::filesystem::remove(dst_shm, ec);
        copy_and_revert(state_.main_path, abs_dst, state_.main_undo);
        copy_and_revert(state_.wal_path, dst_wal, state_.wal_undo);
    }

private:
    struct UndoOp {
        enum class Kind { Write, Truncate, Delete };
        Kind kind = Kind::Write;
        sqlite3_int64 offset = 0;
        sqlite3_int64 prev_size = 0;
        std::vector<unsigned char> pre_image;
    };

    struct SharedState {
        mutable std::mutex mutex;
        std::string main_path;
        std::string wal_path;
        std::string shm_path;
        std::string main_raw;
        std::string wal_raw;
        std::vector<UndoOp> main_undo;
        std::vector<UndoOp> wal_undo;
        std::uint64_t main_syncs = 0;
        std::uint64_t wal_syncs = 0;
        std::uint64_t main_writes = 0;
        std::uint64_t wal_writes = 0;
        std::atomic<bool> power_loss_frozen{false};
    };

    struct File {
        sqlite3_file outer;
        sqlite3_file* inner;
        WalSyncLog* owner;
        Role role;
    };

    static constexpr std::size_t offset() {
        constexpr auto align = alignof(std::max_align_t);
        return (sizeof(File) + align - 1) / align * align;
    }

    static WalSyncLog& self(sqlite3_vfs* vfs) { return *static_cast<WalSyncLog*>(vfs->pAppData); }
    static File& file(sqlite3_file* raw) { return *reinterpret_cast<File*>(raw); }

    bool match_role(const char* name, Role& out) const {
        if (!name) return false;
        std::error_code ec;
        auto p = std::filesystem::path(name).lexically_normal().string();
        std::lock_guard lock(state_.mutex);
        if (!state_.main_path.empty() && (p == state_.main_path || name == state_.main_raw)) {
            out = Role::Main;
            return true;
        }
        if (!state_.wal_path.empty() && (p == state_.wal_path || name == state_.wal_raw)) {
            out = Role::Wal;
            return true;
        }
        return false;
    }

    static std::vector<unsigned char> read_existing_file(const std::filesystem::path& path) {
        std::error_code ec;
        if (!std::filesystem::exists(path, ec)) return {};
        const auto sz = std::filesystem::file_size(path, ec);
        if (ec || sz == 0) return {};
        std::vector<unsigned char> bytes(static_cast<std::size_t>(sz));
        std::ifstream in(path, std::ios::binary);
        if (in) in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(sz));
        return bytes;
    }

    static void apply_undo_to_bytes(std::vector<unsigned char>& bytes, const std::vector<UndoOp>& ops) {
        for (auto it = ops.rbegin(); it != ops.rend(); ++it) {
            const auto& op = *it;
            if (op.kind == UndoOp::Kind::Delete) {
                bytes = op.pre_image;
                continue;
            }
            if (op.kind == UndoOp::Kind::Write) {
                if (op.offset >= 0 && !op.pre_image.empty()) {
                    const auto start = static_cast<std::size_t>(op.offset);
                    if (bytes.size() < start + op.pre_image.size()) {
                        bytes.resize(start + op.pre_image.size(), 0);
                    }
                    std::copy(op.pre_image.begin(), op.pre_image.end(), bytes.begin() + static_cast<std::ptrdiff_t>(start));
                }
                if (op.prev_size >= 0) {
                    bytes.resize(static_cast<std::size_t>(op.prev_size), 0);
                }
                continue;
            }
            if (op.kind == UndoOp::Kind::Truncate) {
                const auto target_sz = static_cast<std::size_t>(std::max<sqlite3_int64>(0, op.prev_size));
                if (op.offset >= 0 && static_cast<std::size_t>(op.offset) < target_sz && !op.pre_image.empty()) {
                    const auto start = static_cast<std::size_t>(op.offset);
                    bytes.resize(target_sz, 0);
                    const auto len = std::min(op.pre_image.size(), target_sz - start);
                    std::copy_n(op.pre_image.begin(), len, bytes.begin() + static_cast<std::ptrdiff_t>(start));
                } else {
                    bytes.resize(target_sz, 0);
                }
            }
        }
    }

    static void write_whole_file(const std::filesystem::path& path, const std::vector<unsigned char>& bytes) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out) throw std::runtime_error("WalSyncLog: cannot rewrite " + path.string());
        if (!bytes.empty()) {
            out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        }
        out.flush();
    }

    static void revert_file_ops(const std::filesystem::path& path, const std::vector<UndoOp>& ops) {
        if (ops.empty()) return;
        std::error_code ec;
        auto bytes = read_existing_file(path);
        const bool had_file = std::filesystem::exists(path, ec);
        apply_undo_to_bytes(bytes, ops);
        if (!had_file && bytes.empty() && ops.back().kind != UndoOp::Kind::Delete) return;
        write_whole_file(path, bytes);
    }

    static void copy_and_revert(const std::filesystem::path& src,
                                const std::filesystem::path& dst,
                                const std::vector<UndoOp>& ops) {
        std::error_code ec;
        const bool src_exists = std::filesystem::exists(src, ec);
        if (!src_exists && ops.empty()) {
            std::filesystem::remove(dst, ec);
            return;
        }
        auto bytes = read_existing_file(src);
        apply_undo_to_bytes(bytes, ops);
        if (!src_exists && bytes.empty()) {
            std::filesystem::remove(dst, ec);
            return;
        }
        write_whole_file(dst, bytes);
    }

    static int vfs_open(sqlite3_vfs* vfs, const char* name, sqlite3_file* raw, int flags, int* out_flags) {
        auto& owner = self(vfs);
        Role role = Role::Main;
        if (!owner.match_role(name, role)) {
            return owner.parent_->xOpen(owner.parent_, name, raw, flags, out_flags);
        }
        auto& f = file(raw);
        f.outer.pMethods = nullptr;
        f.inner = reinterpret_cast<sqlite3_file*>(reinterpret_cast<unsigned char*>(raw) + offset());
        f.inner->pMethods = nullptr;
        f.owner = &owner;
        f.role = role;
        const int rc = owner.parent_->xOpen(owner.parent_, name, f.inner, flags, out_flags);
        if (f.inner->pMethods) {
            if (role == Role::Main && f.inner->pMethods->iVersion >= 2 && f.inner->pMethods->xShmMap) {
                f.outer.pMethods = &methods_v2_;
            } else {
                f.outer.pMethods = &methods_v1_;
            }
        }
        return rc;
    }

    static int io_close(sqlite3_file* raw) {
        auto& f = file(raw);
        const int rc = f.inner->pMethods->xClose(f.inner);
        f.outer.pMethods = nullptr;
        return rc;
    }

    static int io_read(sqlite3_file* raw, void* buf, int amt, sqlite3_int64 ofst) {
        auto* inner = file(raw).inner;
        return inner->pMethods->xRead(inner, buf, amt, ofst);
    }

    static int io_write(sqlite3_file* raw, const void* buf, int amt, sqlite3_int64 ofst) {
        auto& f = file(raw);
        auto& st = f.owner->state_;
        {
            std::lock_guard lock(st.mutex);
            if (st.power_loss_frozen.load(std::memory_order_acquire)) return SQLITE_IOERR_WRITE;
            sqlite3_int64 cur_size = 0;
            const int sz_rc = f.inner->pMethods->xFileSize(f.inner, &cur_size);
            if (sz_rc != SQLITE_OK) return sz_rc;
            UndoOp op;
            op.kind = UndoOp::Kind::Write;
            op.offset = ofst;
            op.prev_size = cur_size;
            if (amt > 0 && ofst >= 0 && ofst < cur_size) {
                const sqlite3_int64 avail = cur_size - ofst;
                const int overlap = static_cast<int>(std::min<sqlite3_int64>(amt, avail));
                op.pre_image.assign(static_cast<std::size_t>(overlap), 0);
                const int rd_rc = f.inner->pMethods->xRead(f.inner, op.pre_image.data(), overlap, ofst);
                if (rd_rc != SQLITE_OK && rd_rc != SQLITE_IOERR_SHORT_READ) return rd_rc;
            }
            if (f.role == Role::Main) {
                st.main_undo.push_back(std::move(op));
                ++st.main_writes;
            } else {
                st.wal_undo.push_back(std::move(op));
                ++st.wal_writes;
            }
        }
        return f.inner->pMethods->xWrite(f.inner, buf, amt, ofst);
    }

    static int io_truncate(sqlite3_file* raw, sqlite3_int64 new_size) {
        auto& f = file(raw);
        auto& st = f.owner->state_;
        {
            std::lock_guard lock(st.mutex);
            if (st.power_loss_frozen.load(std::memory_order_acquire)) return SQLITE_IOERR_TRUNCATE;
            sqlite3_int64 cur_size = 0;
            const int sz_rc = f.inner->pMethods->xFileSize(f.inner, &cur_size);
            if (sz_rc != SQLITE_OK) return sz_rc;
            UndoOp op;
            op.kind = UndoOp::Kind::Truncate;
            op.offset = new_size;
            op.prev_size = cur_size;
            if (new_size >= 0 && new_size < cur_size) {
                const sqlite3_int64 tail_len = cur_size - new_size;
                op.pre_image.assign(static_cast<std::size_t>(tail_len), 0);
                sqlite3_int64 pos = 0;
                while (pos < tail_len) {
                    const int chunk = static_cast<int>(std::min<sqlite3_int64>(tail_len - pos, 65536));
                    const int rd_rc = f.inner->pMethods->xRead(
                        f.inner, op.pre_image.data() + static_cast<std::size_t>(pos), chunk, new_size + pos);
                    if (rd_rc != SQLITE_OK && rd_rc != SQLITE_IOERR_SHORT_READ) return rd_rc;
                    pos += chunk;
                }
            }
            if (f.role == Role::Main) {
                st.main_undo.push_back(std::move(op));
            } else {
                st.wal_undo.push_back(std::move(op));
            }
        }
        return f.inner->pMethods->xTruncate(f.inner, new_size);
    }

    static int io_sync(sqlite3_file* raw, int flags) {
        auto& f = file(raw);
        if (f.owner->state_.power_loss_frozen.load(std::memory_order_acquire)) return SQLITE_IOERR_FSYNC;
        if (f.role == Role::Wal) {
            if (f.owner->fail_wal_sync_.load(std::memory_order_acquire)) {
                return SQLITE_IOERR_FSYNC;
            }
            if (f.owner->fail_wal_sync_on_countdown_.load(std::memory_order_acquire)) {
                const auto seen = f.owner->wal_syncs_since_arm_.fetch_add(1, std::memory_order_acq_rel);
                if (seen >= f.owner->fail_after_wal_syncs_.load(std::memory_order_acquire)) {
                    return SQLITE_IOERR_FSYNC;
                }
            }
        }
        const int rc = f.inner->pMethods->xSync(f.inner, flags);
        if (rc != SQLITE_OK) return rc;
        EventLog* log = nullptr;
        {
            std::lock_guard lock(f.owner->state_.mutex);
            if (f.role == Role::Main) {
                ++f.owner->state_.main_syncs;
                f.owner->state_.main_undo.clear();
            } else {
                ++f.owner->state_.wal_syncs;
                f.owner->state_.wal_undo.clear();
            }
            log = f.owner->log_;
        }
        if (log) log->record(f.role == Role::Wal ? "sync:wal" : "sync:main");
        return SQLITE_OK;
    }

    static int io_size(sqlite3_file* raw, sqlite3_int64* out) {
        auto* inner = file(raw).inner;
        return inner->pMethods->xFileSize(inner, out);
    }
    static int io_lock(sqlite3_file* raw, int mode) {
        auto* inner = file(raw).inner;
        return inner->pMethods->xLock(inner, mode);
    }
    static int io_unlock(sqlite3_file* raw, int mode) {
        auto* inner = file(raw).inner;
        return inner->pMethods->xUnlock(inner, mode);
    }
    static int io_reserved(sqlite3_file* raw, int* out) {
        auto* inner = file(raw).inner;
        return inner->pMethods->xCheckReservedLock(inner, out);
    }
    static int io_control(sqlite3_file* raw, int op, void* arg) {
        auto* inner = file(raw).inner;
        return inner->pMethods->xFileControl(inner, op, arg);
    }
    static int io_sector(sqlite3_file* raw) {
        auto* inner = file(raw).inner;
        return inner->pMethods->xSectorSize(inner);
    }
    static int io_characteristics(sqlite3_file* raw) {
        auto* inner = file(raw).inner;
        return inner->pMethods->xDeviceCharacteristics(inner);
    }
    static int io_shm_map(sqlite3_file* raw, int iPg, int pgsz, int isWrite, void volatile** pp) {
        auto* inner = file(raw).inner;
        return inner->pMethods->xShmMap(inner, iPg, pgsz, isWrite, pp);
    }
    static int io_shm_lock(sqlite3_file* raw, int ofst, int n, int flags) {
        auto* inner = file(raw).inner;
        return inner->pMethods->xShmLock(inner, ofst, n, flags);
    }
    static void io_shm_barrier(sqlite3_file* raw) {
        auto* inner = file(raw).inner;
        inner->pMethods->xShmBarrier(inner);
    }
    static int io_shm_unmap(sqlite3_file* raw, int deleteFlag) {
        auto* inner = file(raw).inner;
        return inner->pMethods->xShmUnmap(inner, deleteFlag);
    }

    inline static const sqlite3_io_methods methods_v1_{
        1, io_close, io_read, io_write, io_truncate, io_sync, io_size, io_lock, io_unlock,
        io_reserved, io_control, io_sector, io_characteristics,
        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};

    inline static const sqlite3_io_methods methods_v2_{
        2, io_close, io_read, io_write, io_truncate, io_sync, io_size, io_lock, io_unlock,
        io_reserved, io_control, io_sector, io_characteristics,
        io_shm_map, io_shm_lock, io_shm_barrier, io_shm_unmap, nullptr, nullptr};

    static int vfs_delete(sqlite3_vfs* vfs, const char* path, int sync_dir) {
        auto& owner = self(vfs);
        Role role = Role::Main;
        if (owner.match_role(path, role)) {
            std::lock_guard lock(owner.state_.mutex);
            if (owner.state_.power_loss_frozen.load(std::memory_order_acquire)) return SQLITE_IOERR_DELETE;
            if (role == Role::Wal && !owner.state_.wal_undo.empty()) {
                UndoOp op;
                op.kind = UndoOp::Kind::Delete;
                op.pre_image = read_existing_file(path);
                owner.state_.wal_undo.push_back(std::move(op));
            }
        }
        return owner.parent_->xDelete(owner.parent_, path, sync_dir);
    }
    static int vfs_access(sqlite3_vfs* vfs, const char* path, int flags, int* out) {
        auto* p = self(vfs).parent_;
        return p->xAccess(p, path, flags, out);
    }
    static int vfs_full_path(sqlite3_vfs* vfs, const char* path, int size, char* out) {
        auto* p = self(vfs).parent_;
        return p->xFullPathname(p, path, size, out);
    }
    static void* vfs_dl_open(sqlite3_vfs* vfs, const char* path) {
        auto* p = self(vfs).parent_;
        return p->xDlOpen(p, path);
    }
    static void vfs_dl_error(sqlite3_vfs* vfs, int size, char* out) {
        auto* p = self(vfs).parent_;
        p->xDlError(p, size, out);
    }
    static void (*vfs_dl_sym(sqlite3_vfs* vfs, void* handle, const char* symbol))(void) {
        auto* p = self(vfs).parent_;
        return p->xDlSym(p, handle, symbol);
    }
    static void vfs_dl_close(sqlite3_vfs* vfs, void* handle) {
        auto* p = self(vfs).parent_;
        p->xDlClose(p, handle);
    }
    static int vfs_randomness(sqlite3_vfs* vfs, int size, char* out) {
        auto* p = self(vfs).parent_;
        return p->xRandomness(p, size, out);
    }
    static int vfs_sleep(sqlite3_vfs* vfs, int micros) {
        auto* p = self(vfs).parent_;
        return p->xSleep(p, micros);
    }
    static int vfs_current_time(sqlite3_vfs* vfs, double* out) {
        auto* p = self(vfs).parent_;
        return p->xCurrentTime(p, out);
    }
    static int vfs_last_error(sqlite3_vfs* vfs, int size, char* out) {
        auto* p = self(vfs).parent_;
        return p->xGetLastError ? p->xGetLastError(p, size, out) : 0;
    }
    static int vfs_current_time_int64(sqlite3_vfs* vfs, sqlite3_int64* out) {
        auto* p = self(vfs).parent_;
        return p->xCurrentTimeInt64(p, out);
    }
    static int vfs_set_system_call(sqlite3_vfs* vfs, const char* name, sqlite3_syscall_ptr call) {
        auto* p = self(vfs).parent_;
        return p->xSetSystemCall ? p->xSetSystemCall(p, name, call) : SQLITE_NOTFOUND;
    }
    static sqlite3_syscall_ptr vfs_get_system_call(sqlite3_vfs* vfs, const char* name) {
        auto* p = self(vfs).parent_;
        return p->xGetSystemCall ? p->xGetSystemCall(p, name) : nullptr;
    }
    static const char* vfs_next_system_call(sqlite3_vfs* vfs, const char* name) {
        auto* p = self(vfs).parent_;
        return p->xNextSystemCall ? p->xNextSystemCall(p, name) : nullptr;
    }

    EventLog* log_ = nullptr;
    sqlite3_vfs* parent_;
    sqlite3_vfs vfs_{};
    std::string name_;
    SharedState state_;
    std::atomic<bool> fail_wal_sync_{false};
    std::atomic<bool> fail_wal_sync_on_countdown_{false};
    std::atomic<std::uint64_t> fail_after_wal_syncs_{0};
    std::atomic<std::uint64_t> wal_syncs_since_arm_{0};
};

}  // namespace neograph::test::durability
