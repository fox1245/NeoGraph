#pragma once

/**
 * The two derived views of a run's stored history that every Program transition store computes from the records
 * it keeps: whether the context publications form an intact chain of epochs, and the hook head of each invocation.
 * Both take typed records in append order. They know no rows, statements or byte formats; a store reads its own
 * rows and hands the records over.
 *
 * Header-only, so a store in another library (the SQLite harness store) uses them without linking a symbol that
 * the Program library does not export.
 */

#include <neograph/program/transition_store.h>

#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace neograph::program::detail::transition {

/**
 * Whether `history`, a run's context publications in append order, is an intact chain of epochs: each publication is
 * a valid append (is_valid_program_context_history_append) to the ones before it, so the first has sequence 1 and
 * no predecessor, and every later one names the epoch before it, follows it by one in sequence, and keeps any claim
 * to extend its request prefix. An empty history is intact. Returns false at the first publication that is not a
 * valid append; whatever that function throws propagates.
 */
inline bool context_chain_is_intact(const std::vector<ProgramContextPublication>& history) {
    std::vector<ProgramContextPublication> prefix;
    prefix.reserve(history.size());
    for (const auto& context : history) {
        if (!is_valid_program_context_history_append(prefix, context)) return false;
        prefix.push_back(context);
    }
    return true;
}

/**
 * The hook heads of a run: one entry per invocation id, the latest one appended, listed in invocation-id order.
 *
 * A store that reads a run's hook entries back in append order calls append_checked() for each entry, so a
 * history in which an entry does not follow the head of its own invocation is refused at that entry. The check
 * runs against the head the fold holds for that invocation: heads the fold already holds were checked when they
 * were appended, and a head that is put() or seeded is taken as checked by the caller.
 */
class HookHeadFold {
public:
    HookHeadFold() = default;

    /** Starts from heads that are already folded (one per invocation, any order). */
    explicit HookHeadFold(const std::vector<HookOutboxEntry>& existing) {
        for (const auto& head : existing) append(head);
    }

    /**
     * Makes `entry` the head of its invocation if it is a valid next head of it
     * (is_valid_program_hook_history_append against `run`), and returns true. Otherwise returns false and keeps
     * the heads as they are. Whatever is_valid_program_hook_history_append throws propagates.
     */
    bool append_checked(const HookOutboxEntry& entry, const ProgramRunRecord& run) {
        std::vector<HookOutboxEntry> previous;
        if (const auto found = heads_.find(entry.data().invocation.id()); found != heads_.end())
            previous.push_back(found->second);
        if (!is_valid_program_hook_history_append(previous, {entry}, run)) return false;
        append(entry);
        return true;
    }

    /** Makes `entry` the head of its invocation without checking it. */
    void append(HookOutboxEntry entry) {
        std::string id = entry.data().invocation.id();
        heads_.insert_or_assign(std::move(id), std::move(entry));
    }

    /** The heads in invocation-id order. */
    std::vector<HookOutboxEntry> heads() && {
        std::vector<HookOutboxEntry> result;
        result.reserve(heads_.size());
        for (auto& [_, head] : heads_) result.push_back(std::move(head));
        heads_.clear();
        return result;
    }

private:
    std::map<std::string, HookOutboxEntry, std::less<>> heads_;
};

/**
 * The hook heads after a publication appends `appended` to `heads` (one per invocation, in invocation-id order): the
 * appended entry wherever both name an invocation, in invocation-id order. The entries are not checked; a store
 * that merges a publication calls this after the publication was validated.
 */
inline std::vector<HookOutboxEntry> hook_heads_after(const std::vector<HookOutboxEntry>& heads,
                                                     std::vector<HookOutboxEntry>        appended) {
    if (appended.empty()) return heads;
    HookHeadFold fold(heads);
    for (auto& entry : appended) fold.append(std::move(entry));
    return std::move(fold).heads();
}

}  // namespace neograph::program::detail::transition
