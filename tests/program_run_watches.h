#pragma once

#include <neograph/program/program.h>
#include "run_control.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neograph::program_test {

inline constexpr std::chrono::seconds kWatchEventBound{600};

// Records the run ids of attempts whose coroutine has ended, through the runtime's test seam, so a test waits for an
// attempt to stop rather than for time to pass. One watch at a time; it removes the seam when it goes away.
class AttemptFinishWatch {
public:
    AttemptFinishWatch() {
        {
            std::lock_guard lock(mutex());
            finished().clear();
        }
        neograph::program::detail::set_attempt_finished_observer_for_testing(&AttemptFinishWatch::record);
    }
    ~AttemptFinishWatch() { neograph::program::detail::set_attempt_finished_observer_for_testing(nullptr); }
    AttemptFinishWatch(const AttemptFinishWatch&)            = delete;
    AttemptFinishWatch& operator=(const AttemptFinishWatch&) = delete;

    bool wait_for(const std::string& run_id, std::uint64_t attempt) {
        std::unique_lock lock(mutex());
        // A watchdog, not the verdict: under sanitizers an attempt whose every publication is refused takes a while
        // to make its bounded retries.
        return cv().wait_for(lock, kWatchEventBound,
                             [&] { return finished().count({run_id, attempt}) > 0; });
    }

    bool has_finished(const std::string& run_id, std::uint64_t attempt) const {
        std::lock_guard lock(mutex());
        return finished().count({run_id, attempt}) > 0;
    }

    std::string describe() const {
        std::lock_guard lock(mutex());
        std::string     out = "[";
        bool            first = true;
        for (const auto& [run_id, attempt] : finished()) {
            if (!first) out += ", ";
            first = false;
            out += run_id + "#" + std::to_string(attempt);
        }
        out += "]";
        return out;
    }

private:
    static void record(std::string_view run_id, std::uint64_t attempt) {
        {
            std::lock_guard lock(mutex());
            finished().emplace(std::string(run_id), attempt);
        }
        cv().notify_all();
    }
    static std::mutex& mutex() {
        static std::mutex value;
        return value;
    }
    static std::condition_variable& cv() {
        static std::condition_variable value;
        return value;
    }
    static std::multiset<std::pair<std::string, std::uint64_t>>& finished() {
        static std::multiset<std::pair<std::string, std::uint64_t>> value;
        return value;
    }
};

// Records the parent run ids and failure codes of automatic continuations whose coroutine has ended, through the
// runtime's test seam, so a test waits for a continuation to finish rather than for time to pass. One watch at a
// time; it removes the seam when it goes away.
class ParentContinuationWatch {
public:
    struct Entry {
        std::string owner_scope;
        std::string parent_run_id;
        std::string failure_code;
    };

    ParentContinuationWatch() {
        {
            std::lock_guard lock(mutex());
            ended().clear();
        }
        neograph::program::detail::set_parent_continuation_observer_for_testing(&ParentContinuationWatch::record);
    }
    ~ParentContinuationWatch() {
        neograph::program::detail::set_parent_continuation_observer_for_testing(nullptr);
    }
    ParentContinuationWatch(const ParentContinuationWatch&)            = delete;
    ParentContinuationWatch& operator=(const ParentContinuationWatch&) = delete;

    bool wait_for(const std::string& parent_run_id, std::size_t count = 1,
                  std::string_view owner_scope = "tenant:runtime") {
        std::unique_lock lock(mutex());
        // A watchdog, not the verdict: under sanitizers a continuation and its store work can take a while.
        return cv().wait_for(lock, kWatchEventBound, [&] {
            std::size_t matched = 0;
            for (const auto& entry : ended()) {
                if (entry.owner_scope == owner_scope && entry.parent_run_id == parent_run_id) ++matched;
            }
            return matched >= count;
        });
    }

    std::vector<std::string> failure_codes(const std::string& parent_run_id,
                                           std::string_view   owner_scope = "tenant:runtime") const {
        std::lock_guard          lock(mutex());
        std::vector<std::string> codes;
        for (const auto& entry : ended()) {
            if (entry.owner_scope == owner_scope && entry.parent_run_id == parent_run_id)
                codes.push_back(entry.failure_code);
        }
        return codes;
    }

    std::string describe() const {
        std::lock_guard lock(mutex());
        std::string     out = "[";
        bool            first = true;
        for (const auto& entry : ended()) {
            if (!first) out += ", ";
            first = false;
            out += entry.parent_run_id + ":" + (entry.failure_code.empty() ? "<ok>" : entry.failure_code);
        }
        out += "]";
        return out;
    }

private:
    static void record(std::string_view owner_scope, std::string_view parent_run_id,
                       std::string_view failure_code) {
        {
            std::lock_guard lock(mutex());
            ended().push_back(
                Entry{std::string(owner_scope), std::string(parent_run_id), std::string(failure_code)});
        }
        cv().notify_all();
    }
    static std::mutex& mutex() {
        static std::mutex value;
        return value;
    }
    static std::condition_variable& cv() {
        static std::condition_variable value;
        return value;
    }
    static std::vector<Entry>& ended() {
        static std::vector<Entry> value;
        return value;
    }
};

inline const char* wake_paused_parent_reason_name(neograph::program::detail::WakePausedParentReason reason) noexcept {
    using neograph::program::detail::WakePausedParentReason;
    switch (reason) {
        case WakePausedParentReason::NotInterrupted: return "NotInterrupted";
        case WakePausedParentReason::NoCheckpoint: return "NoCheckpoint";
        case WakePausedParentReason::NotPausedOnChildren: return "NotPausedOnChildren";
        case WakePausedParentReason::ChildNotFinal: return "ChildNotFinal";
        case WakePausedParentReason::ContinuationInFlight: return "ContinuationInFlight";
        case WakePausedParentReason::TakenByAnotherCaller: return "TakenByAnotherCaller";
        case WakePausedParentReason::Continued: return "Continued";
        case WakePausedParentReason::Failed: return "Failed";
    }
    return "Unknown";
}

// Records every return of `ProgramRuntime::wake_paused_parent` through the runtime's test seam, with the parent run id,
// the typed reason enum, and (for ChildNotFinal) the child run id.
class WakePausedParentWatch {
public:
    struct Entry {
        std::string                                       parent_run_id;
        neograph::program::detail::WakePausedParentReason reason;
        std::string                                       child_run_id;
    };

    WakePausedParentWatch() {
        {
            std::lock_guard lock(mutex());
            entries().clear();
        }
        neograph::program::detail::set_wake_paused_parent_observer_for_testing(&WakePausedParentWatch::record);
    }
    ~WakePausedParentWatch() {
        neograph::program::detail::set_wake_paused_parent_observer_for_testing(nullptr);
    }
    WakePausedParentWatch(const WakePausedParentWatch&)            = delete;
    WakePausedParentWatch& operator=(const WakePausedParentWatch&) = delete;

    // Waits until `wake_paused_parent` has returned `reason` for `parent_run_id` `count` times. A watchdog, not the
    // verdict: the wait ends when the return is recorded.
    bool wait_for(const std::string& parent_run_id, neograph::program::detail::WakePausedParentReason reason,
                  std::size_t count = 1) {
        std::unique_lock lock(mutex());
        return cv().wait_for(lock, kWatchEventBound, [&] { return matching(parent_run_id, reason) >= count; });
    }

    std::size_t count_of(const std::string& parent_run_id,
                         neograph::program::detail::WakePausedParentReason reason) const {
        std::lock_guard lock(mutex());
        return matching(parent_run_id, reason);
    }

    template <class Fixture>
    std::string describe(Fixture& fixture, const std::string& parent_run_id,
                         std::string_view owner_scope = "tenant:runtime") const {
        std::vector<Entry> snapshot;
        {
            std::lock_guard lock(mutex());
            snapshot = entries();
        }
        std::string out = "wake_paused_parent reasons for " + parent_run_id + ": [";
        bool        first = true;
        for (const auto& entry : snapshot) {
            if (entry.parent_run_id != parent_run_id) continue;
            if (!first) out += ", ";
            first = false;
            out += wake_paused_parent_reason_name(entry.reason);
            if (entry.reason == neograph::program::detail::WakePausedParentReason::ChildNotFinal) {
                out += "(child=" + entry.child_run_id + ", stored_state=";
                try {
                    const auto stored_child = fixture.journal->load(std::string(owner_scope), entry.child_run_id);
                    if (!stored_child) {
                        out += "<missing>";
                    } else {
                        out += std::string(to_string(stored_child->continuation().state)) +
                               " attempt=" + std::to_string(stored_child->continuation().attempt);
                    }
                } catch (const std::exception& error) {
                    out += std::string("<load threw: ") + error.what() + ">";
                } catch (...) {
                    out += "<load threw>";
                }
                out += ")";
            }
        }
        out += "]";
        return out;
    }

private:
    static void record(std::string_view                                  parent_run_id,
                       neograph::program::detail::WakePausedParentReason reason,
                       std::string_view                                  child_run_id) {
        {
            std::lock_guard lock(mutex());
            entries().push_back(Entry{std::string(parent_run_id), reason, std::string(child_run_id)});
        }
        cv().notify_all();
    }
    static std::size_t matching(const std::string& parent_run_id,
                                neograph::program::detail::WakePausedParentReason reason) {
        std::size_t matched = 0;
        for (const auto& entry : entries()) {
            if (entry.parent_run_id == parent_run_id && entry.reason == reason) ++matched;
        }
        return matched;
    }
    static std::mutex& mutex() {
        static std::mutex value;
        return value;
    }
    static std::condition_variable& cv() {
        static std::condition_variable value;
        return value;
    }
    static std::vector<Entry>& entries() {
        static std::vector<Entry> value;
        return value;
    }
};

}  // namespace neograph::program_test
