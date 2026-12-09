#pragma once

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#if defined(NEOGRAPH_PROGRAM_TESTING)
#include <functional>
#endif

namespace neograph::program::detail {

/// The room of a run's barest end. An end refused for a document limit comes down to a smaller end and then to the
/// barest end (runtime.cpp, barest_end), which has the end's own status (Failed for a Completed end), its usage, budget,
/// checkpoint and budget records, and no output. The room for that end is taken when work is admitted, as a log takes
/// the room of the records an abort writes: a run's or a child's start, a fork and a recorded replay are refused before
/// anything is stored when the end would not fit, a priced call before it is sent when its record would not fit beside
/// it.
///
/// What the room counts: what the barest end repeats of the run's first record, the run's own values it names, and the
/// monetary records of the run's priced calls. While a run stands in Fits, its barest end with those parts fits the
/// document limit. A priced call holds the room of its record at its bound until it settles (monetary.cpp,
/// record_room_bound): what its quote fixes at its charge, the pricing's entry and rows at the largest the catalogue its
/// hold was priced with can give, and the parts no data bounds (the estimate's assumptions, the reason, the upstream
/// name) at the record's validation bounds. When it settles, what its record does not take comes back. A refusal for
/// size therefore says that the run cannot take the call and still end, as far as its admission can know: calls in
/// flight hold room at their bound, so a run close to its limit can be refused a call that would have fitted after
/// other calls settled. The refusal names the room the run had, the room the call asked for and the room the calls in
/// flight held (room_left, room_asked, room_in_flight).
///
/// What the room does not count, and where a run behaves as it did before the room was kept (no check, no refusal):
/// - the provider effects and the usage reports a provider call leaves in the run's authority: a run that made a
///   provider call can stand in Fits while its barest end does not fit;
/// - an attempt that takes a stored record over (a takeover, a resume, a reconcile): it keeps no room, and no priced
///   call of it is refused for size;
/// - the successors a replacement or a graph migration starts: their first records take no room;
/// - an end that keeps a pending effect (Interrupted, AmbiguousEffect): it is never replaced by a smaller end and has no
///   room taken for it;
/// - a monetary record settled without a hold of room (ProgramMonetaryAccount::settle without a bound, as a host's own
///   broker settles), one restored from a journal, and one that charges more than its call took: each is counted at its
///   charge, and a run one takes past the limit stands in LeftByUnboundedPart.
///
/// Where a run stands as to the room of its barest end.
enum class EndRoomState : std::uint8_t {
    /// Every barest end the run can reach fits, and the account keeps it so: an admission that would pass the limit is
    /// refused.
    Fits,
    /// A record counted at its charge beyond what its admission took (one over its bound, or one restored from a journal)
    /// took the run past the limit: the run keeps the behaviour of a run admitted without the room, and no admission is
    /// refused for it.
    LeftByUnboundedPart,
    /// The run was admitted, or its record taken over, without that room: no admission is refused for it.
    WithoutRoom,
};

/// What a debit for an admission found, taken under the account's lock together with its decision.
struct EndRoomDebit {
    /// Whether the admission was debited.
    bool        admitted = false;
    /// What the account held before the debit, and what the admission asked for.
    std::size_t used  = 0;
    std::size_t asked = 0;
    /// The room the run had before the debit (the limit less what it held), and the part of what it held that
    /// admissions in flight hold at their bound.
    std::size_t left      = 0;
    std::size_t in_flight = 0;
};

#if defined(NEOGRAPH_PROGRAM_TESTING)
/// Testing only: told each debit a priced call's admission asks of the room of its run's barest end, after the decision
/// and outside every lock of the run's accounts (a journaling broker still holds its journal). An empty observer
/// removes it.
using EndRoomDebitObserver = std::function<void(const EndRoomDebit&)>;
void set_end_room_debit_observer_for_testing(EndRoomDebitObserver observer);
void report_end_room_debit(const EndRoomDebit& debit);
#endif

/// The room of a run's barest end, kept as an account in the store's own measure (the charge of a canonical text,
/// canonical_json_text_measure): `used` is the charge of the largest barest end the run can reach with what it holds,
/// each admission in flight counted at its bound; `limit` is the document limit that charge must stay within.
class EndRoomAccount {
public:
    /// `result_copies` is how often the barest end carries its result (a child's relation row carries it again): each
    /// settled record of the result takes its room that often. `record_list_charge` is what the first record of the
    /// result's list takes besides its own charge (the result names the list only when it holds a record).
    EndRoomAccount(std::size_t used, std::size_t limit, EndRoomState state, std::size_t result_copies,
                   std::size_t record_list_charge) noexcept
        : used_(used), limit_(limit), state_(state), result_copies_(result_copies),
          record_list_charge_(record_list_charge) {}

    /// Holds `bound` for an admission until it settles: not admitted, with nothing held, when the run fits and `bound`
    /// would take it past the limit. A run that does not fit holds it and is never refused. The check and the hold are
    /// one step under the account's lock, so of two admissions that fit only alone one is refused, and what the debit
    /// reports is what that step found.
    EndRoomDebit try_hold(std::size_t bound) noexcept {
        std::lock_guard lock(mutex_);
#if defined(NEOGRAPH_PROGRAM_TESTING)
        largest_debit_ = bound > largest_debit_ ? bound : largest_debit_;
#endif
        EndRoomDebit debit{false, used_, bound, used_ > limit_ ? 0 : limit_ - used_, in_flight_};
        if (state_ == EndRoomState::Fits && (used_ > limit_ || bound > limit_ - used_)) return debit;
        used_          = saturating_add(used_, bound);
        in_flight_     = saturating_add(in_flight_, bound);
        debit.admitted = true;
        return debit;
    }
    /// Ends a hold of `taken` whose admission settled a part charged `charge`: what the part did not take comes back;
    /// a part charged more than its hold is counted as a part nothing bounds. Never refuses.
    void settle_hold(std::size_t taken, std::size_t charge) noexcept {
        std::lock_guard lock(mutex_);
        in_flight_ -= taken < in_flight_ ? taken : in_flight_;
        if (charge <= taken)
            used_ -= taken - charge < used_ ? taken - charge : used_;
        else
            count_unbounded_locked(charge - taken);
    }
    /// Ends a hold of `taken` whose admission settled nothing: all of it comes back.
    void release_hold(std::size_t taken) noexcept {
        std::lock_guard lock(mutex_);
        in_flight_ -= taken < in_flight_ ? taken : in_flight_;
        used_ -= taken < used_ ? taken : used_;
    }
    /// Counts `charge` of a part that nothing bounds before it is known: never refused; a run it takes past the limit
    /// leaves the room for good.
    void count_unbounded(std::size_t charge) noexcept {
        std::lock_guard lock(mutex_);
        count_unbounded_locked(charge);
    }
    std::size_t used() const noexcept {
        std::lock_guard lock(mutex_);
        return used_;
    }
    EndRoomState state() const noexcept {
        std::lock_guard lock(mutex_);
        return state_;
    }
    std::size_t result_copies() const noexcept { return result_copies_; }
    std::size_t record_list_charge() const noexcept { return record_list_charge_; }
#if defined(NEOGRAPH_PROGRAM_TESTING)
    /// Testing only: the largest debit the account was asked for.
    std::size_t largest_debit_for_testing() const noexcept {
        std::lock_guard lock(mutex_);
        return largest_debit_;
    }
#endif

private:
    static std::size_t saturating_add(std::size_t left, std::size_t right) noexcept {
        return right > SIZE_MAX - left ? SIZE_MAX : left + right;
    }
    void count_unbounded_locked(std::size_t charge) noexcept {
        used_ = saturating_add(used_, charge);
        if (state_ == EndRoomState::Fits && used_ > limit_) state_ = EndRoomState::LeftByUnboundedPart;
    }

    mutable std::mutex mutex_;
    std::size_t        used_;
    std::size_t        in_flight_ = 0;
    const std::size_t  limit_;
    EndRoomState       state_;
    const std::size_t  result_copies_;
    const std::size_t  record_list_charge_;
#if defined(NEOGRAPH_PROGRAM_TESTING)
    std::size_t largest_debit_ = 0;
#endif
};

/// The values of a run that its barest end names besides what it repeats of the run's first record, each counted with
/// the value its own place holds: the trace of a child's run (derived from its run id when it was started without one)
/// and the trace its parent's relation row names (the one it was started with, which may be empty) are two values. (The
/// operation a barest end names is the root's, as its failure is: the same for every run. A run that starts, and a
/// child, is its own logical run: its run id names both.) The receipt of a child's link, which the relation row names,
/// is a value of the run too: its length is the link's own. (The link's id is a sha256 identity, of one length for every
/// link.)
enum class EndRoomSlot : std::uint8_t {
    OwnerScope,
    RunId,
    TraceId,
    ParentRunId,
    CoreThread,
    RelationTraceId,
    LinkReceipt
};
inline constexpr EndRoomSlot kEndRoomSlots[] = {EndRoomSlot::OwnerScope,      EndRoomSlot::RunId,
                                                EndRoomSlot::TraceId,         EndRoomSlot::ParentRunId,
                                                EndRoomSlot::CoreThread,      EndRoomSlot::RelationTraceId,
                                                EndRoomSlot::LinkReceipt};
inline constexpr std::size_t kEndRoomSlotCount = sizeof(kEndRoomSlots) / sizeof(kEndRoomSlots[0]);

/// What a version keeps of the room of the barest ends of its runs of one shape (EndRoomShape), measured on stand-ins of
/// its first such run with an empty input (runtime.cpp, end_room_model). How often the end names a value is measured
/// when a run of the shape holds the value at another charge than that stand-in (end_room_value_counts), and kept.
struct EndRoomModel {
    std::size_t largest     = 0;  // the charge of the stand-in's largest barest end, every status and limit
    std::size_t base_end    = 0;  // the charge of its barest end at the status the counts are measured by
    std::size_t base_record = 0;  // the charge of its first record's text
    std::size_t base_input  = 0;  // the charge of its input
    std::array<std::size_t, kEndRoomSlotCount> base_value{};  // the charge of each of its values that has a place
    // How often the end names each value beyond the record, once measured.
    std::array<std::optional<std::size_t>, kEndRoomSlotCount> per_value{};
    std::size_t input_copies       = 0;  // how often it repeats the input beyond the record
    std::size_t result_copies      = 0;  // how often it carries its result
    std::size_t record_list_charge = 0;  // what the first record's list takes besides it
    std::size_t constant_depth     = 0;  // the depth of the deepest end without the input
    std::size_t input_depth_offset = 0;  // how much deeper the input sits than in the record
};

/// What decides the shape of a run's first record and of its barest end besides the run's own values, within one
/// materialization of a version: whether the run is a child (its parent's relation row is in its end), and whether the
/// granted budget holds a retry ceiling (the record states that budget, the end its own). Every child of a version has
/// one shape whichever link spawned it: what its link adds is counted as its receipt's value (EndRoomSlot::LinkReceipt).
struct EndRoomShape {
    bool relation_row  = false;
    bool retry_ceiling = false;
    auto operator<=>(const EndRoomShape&) const = default;
};

/// The models of one materialization of a version, by shape. A materialization owns its own (MaterializedProgram), so
/// a model lives as long as the version it belongs to and no longer: a process that admits and drops versions keeps no
/// model of a version it dropped. One lookup under the table's lock per start; a start that finds no model measures one
/// under the table's measure lock (measure_lock), after looking again, so that starts of one shape at the same time
/// measure it once and the later ones take it; a start that needs a count the model lacks measures it the same way. A
/// measure that fails keeps nothing: the next start measures again.
class EndRoomModels {
public:
    EndRoomModels() = default;
    ~EndRoomModels();
    EndRoomModels(const EndRoomModels&)            = delete;
    EndRoomModels& operator=(const EndRoomModels&) = delete;

    std::optional<EndRoomModel> find(const EndRoomShape& shape) const;
    /// Keeps `model` for `shape` unless one is kept already, and returns the one kept, with every count of `model` that
    /// it lacked added to it (a count kept is never replaced).
    EndRoomModel keep(const EndRoomShape& shape, const EndRoomModel& model);
    /// Held while a model is measured: one measure at a time in this table.
    std::unique_lock<std::mutex> measure_lock();

private:
    mutable std::mutex                  mutex_;
    std::mutex                          measuring_;
    std::map<EndRoomShape, EndRoomModel> models_;
};

}  // namespace neograph::program::detail
