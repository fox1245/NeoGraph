// The typed decode of a command journal entry, by its content.
//
// What the decode of a stored entry reads, shown on the decode itself: the same stored bytes give the same typed value
// wherever they sit in a transaction and whatever the decoder decoded before; the nesting bound of the decoder is an
// input of the decode, not part of the bytes.

#include "fixtures/record_v3_cases.h"
#include "canonical_json.h"
#include "json_tree.h"
#include "record_v3_error.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"
#include "record_v3_tuple.h"
#include "record_v3_typed.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <typeinfo>
#include <utility>
#include <vector>

namespace neograph::program::detail::record_v3 {
namespace {

constexpr RecordLimits kLimits{300};

struct Placed {
    std::vector<StreamScope>               scopes;
    std::vector<std::vector<SegmentEntry>> entries;
    std::vector<std::vector<std::size_t>>  peers;
    std::vector<EntryRef>                  refs;  // one per text, in the order given
};

// `texts` in one transaction, each in the segment of its own stream, in the order given.
Placed place(const std::vector<std::string>& texts) {
    TransactionEncoder               encoder(kLimits);
    Placed                           out;
    std::map<StreamKind, std::size_t> seg_by_kind;
    const SegmentRouter segment_of_kind = [&](StreamKind kind) -> std::optional<std::size_t> {
        const auto it = seg_by_kind.find(kind);
        if (it != seg_by_kind.end()) return it->second;
        StreamScope       scope{kind, 1, {}, {}};
        const std::size_t idx = encoder.add_segment(scope);
        out.scopes.push_back(std::move(scope));
        seg_by_kind[kind] = idx;
        return idx;
    };
    const FormatEntry* command_format = find_format(kCommandJournalEntryFormat);
    if (command_format == nullptr) throw std::logic_error("the schema declares no command journal entry format");
    for (const std::string& text : texts) {
        out.refs.push_back(encoder.add_record_tree(*segment_of_kind(command_format->owning_stream), text, segment_of_kind));
    }
    for (std::size_t s = 0; s < encoder.segment_count(); ++s) out.peers.push_back(encoder.peers(s));
    out.entries = encoder.finish();
    return out;
}

TransactionDecoder decoder_of(const Placed& placed, RecordLimits limits = kLimits) {
    TransactionDecoder decoder(limits);
    for (std::size_t s = 0; s < placed.scopes.size(); ++s) {
        (void)decoder.add_segment(placed.scopes[s], placed.entries[s], placed.peers[s]);
    }
    return decoder;
}

// A join of `members` spawns, pending.
ProgramJavaScriptCommandJournalEntry join_entry(std::size_t members, std::uint64_t sequence = 1) {
    std::vector<JavaScriptCommand> spawned;
    for (std::size_t i = 0; i < members; ++i) {
        spawned.push_back(JavaScriptCommand::spawn("journal:member-" + std::to_string(i), "child",
                                                   json{{"index", static_cast<std::uint64_t>(i)}}));
    }
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        sequence, record_v3_cases::digest('b'), 1, JavaScriptCommand::join("journal:join", "all", std::move(spawned)),
        std::nullopt, std::nullopt});
}

// A completed call whose result nests `depth` objects.
ProgramJavaScriptCommandJournalEntry deep_result_entry(std::size_t depth) {
    json value = json{{"leaf", 1}};
    for (std::size_t i = 1; i < depth; ++i) value = json{{"inner", std::move(value)}};
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        2, record_v3_cases::digest('b'), 1, JavaScriptCommand::call_core("journal:golden", "main", json{{"input", 1}}),
        record_v3_cases::digest('8'), json{{"status", "completed"}, {"value", std::move(value)}}});
}

std::string text_of(const std::optional<json>& value) {
    return value.has_value() ? neograph::detail::canonical_json_bytes(*value) : std::string("<none>");
}

// Every member a reader of a typed entry can see.
std::string describe(const ProgramJavaScriptCommandJournalEntry& entry) {
    return entry.id() + "|" + entry.coordinate_id() + "|" + std::to_string(entry.sequence()) + "|" + entry.bundle_id() +
           "|" + std::to_string(entry.command_ordinal()) + "|" +
           neograph::detail::canonical_json_bytes(entry.command().to_json()) + "|" +
           entry.effect_identity().value_or("<none>") + "|" + text_of(entry.terminal_result()) + "|" +
           text_of(entry.settled_members()) + "|" + text_of(entry.await_started_at()) + "|" +
           (entry.pending() ? "pending" : "") + (entry.completed() ? "completed" : "") + "|" + entry.serialize_canonical();
}

// The outcome of one decode: the value's description, or the refusal's type and, for a record refusal, its code.
std::string outcome_of(const std::function<ProgramJavaScriptCommandJournalEntry()>& decode) {
    try {
        return "value " + describe(decode());
    } catch (const RecordV3Error& error) {
        return std::string("RecordV3Error ") + std::to_string(static_cast<int>(error.code())) + " " + error.what();
    } catch (const std::exception& error) {
        return std::string(typeid(error).name()) + " " + error.what();
    }
}

TEST(RecordV3DecodeMemoPurity, TheSameStoredBytesGiveTheSameValueAtAnyPositionAndAfterAnyOtherDecode) {
    const auto entry = join_entry(8);
    const auto other = record_v3_cases::command_entry(1, true);
    const Placed alone  = place({entry.serialize_canonical()});
    const Placed behind = place({other.serialize_canonical(), record_v3_cases::command_settled_entry().serialize_canonical(),
                                 entry.serialize_canonical()});
    const EntryRef at_alone  = alone.refs.back();
    const EntryRef at_behind = behind.refs.back();
    ASSERT_NE(at_alone.index, at_behind.index) << "the two transactions hold the entry at different positions";
    ASSERT_EQ(alone.entries[at_alone.segment][at_alone.index], behind.entries[at_behind.segment][at_behind.index])
        << "the stored entry is the same bytes in both";

    TransactionDecoder first = decoder_of(alone);
    const std::string  want  = describe(entry);
    EXPECT_EQ(describe(decode_typed_command_journal_entry(first, at_alone.segment, at_alone.index)), want);
    EXPECT_EQ(describe(decode_typed_command_journal_entry(first, at_alone.segment, at_alone.index)), want)
        << "a second decode by the same decoder";

    TransactionDecoder second = decoder_of(behind);
    for (std::size_t i = 0; i + 1 < behind.refs.size(); ++i) {
        (void)decode_typed_command_journal_entry(second, behind.refs[i].segment, behind.refs[i].index);
    }
    EXPECT_EQ(describe(decode_typed_command_journal_entry(second, at_behind.segment, at_behind.index)), want)
        << "after other entries of its segment were decoded";
}

// The decoder's nesting bound is an input of the decode: the same bytes are refused under a bound they exceed and give
// the value under one they fit, and under one bound two decoders give the same outcome.
TEST(RecordV3DecodeMemoPurity, TheNestingBoundIsAnInputOfTheDecodeAndTheBytesAreTheOther) {
    const auto   entry  = deep_result_entry(12);
    const Placed placed = place({entry.serialize_canonical()});
    const EntryRef at   = placed.refs.back();
    std::optional<std::size_t> lowest_accepted;
    std::optional<std::size_t> typed_only_refusal;  // a bound the rebuild passes and the typed members do not
    for (std::size_t bound = 1; bound <= 24; ++bound) {
        const RecordLimits limits{bound};
        const auto         decode = [&] {
            TransactionDecoder decoder = decoder_of(placed, limits);
            return decode_typed_command_journal_entry(decoder, at.segment, at.index);
        };
        const std::string outcome = outcome_of(decode);
        EXPECT_EQ(outcome_of(decode), outcome) << "bound " << bound;
        if (outcome.rfind("value ", 0) == 0) {
            if (!lowest_accepted) lowest_accepted = bound;
            EXPECT_EQ(outcome, "value " + describe(entry)) << "bound " << bound;
        } else if (lowest_accepted) {
            ADD_FAILURE() << "bound " << bound << " refuses what a lower bound accepted: " << outcome;
        }
        if (!typed_only_refusal && outcome.rfind("value ", 0) != 0) {
            TransactionDecoder decoder = decoder_of(placed, limits);
            bool               rebuilt = true;
            try {
                (void)decoder.rebuild_and_verify(at.segment, at.index);
            } catch (const std::exception&) {
                rebuilt = false;
            }
            if (rebuilt) typed_only_refusal = bound;
        }
    }
    ASSERT_TRUE(lowest_accepted.has_value()) << "some bound up to 24 holds a result nested 12 deep";
    EXPECT_GT(*lowest_accepted, 1U) << "the lowest bound refuses the same bytes: the bound decides the outcome";
    RecordProperty("lowest_accepted_bound", std::to_string(*lowest_accepted));
    RecordProperty("bound_refused_by_the_typed_members_only",
                   typed_only_refusal ? std::to_string(*typed_only_refusal) : std::string("none"));
}


// ---- The memo of the typed decode ----

constexpr std::size_t kRoomyBudget = std::size_t{1} << 26;

// A join whose source site ends in `tag`: entries of different tags of one length have stored bytes of one length.
ProgramJavaScriptCommandJournalEntry tagged_join(char tag, std::size_t members = 8) {
    std::vector<JavaScriptCommand> spawned;
    for (std::size_t i = 0; i < members; ++i) {
        spawned.push_back(JavaScriptCommand::spawn("journal:member-" + std::to_string(i), "child",
                                                   json{{"index", static_cast<std::uint64_t>(i)}}));
    }
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        1, record_v3_cases::digest('b'), 1,
        JavaScriptCommand::join(std::string("journal:join-") + tag, "all", std::move(spawned)), std::nullopt,
        std::nullopt});
}

ProgramJavaScriptCommandJournalEntry decode_at(const Placed& placed, CommandEntryMemo* memo,
                                               RecordLimits limits = kLimits) {
    TransactionDecoder decoder = decoder_of(placed, limits);
    const EntryRef     at      = placed.refs.back();
    return decode_typed_command_journal_entry(decoder, at.segment, at.index, memo);
}

// What one held entry is charged, measured on a memo with room for it.
std::size_t charge_of(const Placed& placed) {
    CommandEntryMemo memo(kRoomyBudget);
    (void)decode_at(placed, &memo);
    return memo.stats_for_testing().bytes;
}

TEST(RecordV3DecodeMemo, EveryDecodeOfOneContentSharesTheValueTheFirstOneBuilt) {
    const auto   entry  = join_entry(16);
    const Placed alone  = place({entry.serialize_canonical()});
    const Placed behind = place({record_v3_cases::command_entry(1, true).serialize_canonical(), entry.serialize_canonical()});
    const std::string want = describe(entry);

    reset_typed_command_entry_builds_for_testing();
    for (int i = 0; i < 3; ++i) EXPECT_EQ(describe(decode_at(alone, nullptr)), want);
    EXPECT_EQ(typed_command_entry_builds_for_testing(entry.id()), 3U) << "without a memo every decode builds the value";

    reset_typed_command_entry_builds_for_testing();
    CommandEntryMemo memo(kRoomyBudget);
    for (int i = 0; i < 3; ++i) EXPECT_EQ(describe(decode_at(alone, &memo)), want);
    for (int i = 0; i < 2; ++i) EXPECT_EQ(describe(decode_at(behind, &memo)), want) << "the same bytes elsewhere";
    EXPECT_EQ(typed_command_entry_builds_for_testing(entry.id()), 1U);
    const auto stats = memo.stats_for_testing();
    EXPECT_EQ(stats.built, 1U);
    EXPECT_EQ(stats.hits, 4U);
    EXPECT_EQ(stats.entries, 1U);
}

// A stored byte changed under an entry the memo holds: the decode refuses, or gives a value, as a decode without the
// memo does, at every byte of the tuple and of the own id.
TEST(RecordV3DecodeMemo, AChangedStoredByteIsDecodedAsWithoutTheMemo) {
    const auto   entry  = join_entry(4);
    const Placed placed = place({entry.serialize_canonical()});
    CommandEntryMemo memo(kRoomyBudget);
    ASSERT_EQ(describe(decode_at(placed, &memo)), describe(entry));
    const EntryRef at = placed.refs.back();
    const auto changed_outcomes = [&](const std::function<void(SegmentEntry&, std::size_t)>& change, std::size_t size) {
        for (std::size_t i = 0; i < size; ++i) {
            Placed other = placed;
            change(other.entries[at.segment][at.index], i);
            const std::string without = outcome_of([&] { return decode_at(other, nullptr); });
            const std::string with    = outcome_of([&] { return decode_at(other, &memo); });
            EXPECT_EQ(with, without) << "byte " << i;
        }
    };
    const SegmentEntry& stored = placed.entries[at.segment][at.index];
    changed_outcomes([](SegmentEntry& e, std::size_t i) { e.tuple[i] = static_cast<char>(e.tuple[i] ^ 0x01); },
                     stored.tuple.size());
    ASSERT_TRUE(stored.own_id.has_value());
    changed_outcomes([](SegmentEntry& e, std::size_t i) { (*e.own_id)[i] = static_cast<char>((*e.own_id)[i] ^ 0x01); },
                     stored.own_id->size());
    EXPECT_EQ(memo.stats_for_testing().hits, 0U) << "no changed content is answered by the memo";
}

// Two valid entries whose stored bytes differ only in their first or only in their last members.
TEST(RecordV3DecodeMemo, EntriesWhoseBytesDifferAnywhereDoNotShareAValue) {
    const auto first = join_entry(8, 1);
    const auto later = join_entry(8, 2);  // differs in the first member of the tuple only
    const auto start = record_v3_cases::command_entry(1, false);
    const auto done  = record_v3_cases::command_entry(1, true);  // differs in the result, near the end only
    CommandEntryMemo memo(kRoomyBudget);
    for (const auto* entry : {&first, &later, &start, &done, &first, &later, &start, &done}) {
        EXPECT_EQ(describe(decode_at(place({entry->serialize_canonical()}), &memo)), describe(*entry));
    }
    const auto stats = memo.stats_for_testing();
    EXPECT_EQ(stats.built, 4U);
    EXPECT_EQ(stats.hits, 4U);
}

// The nesting bound is part of the key: a value decoded under one bound is not shared by a decode under another, and
// under every bound the decode gives what it gives without the memo.
TEST(RecordV3DecodeMemo, DecodesUnderAnotherNestingBoundDoNotShareAValue) {
    const auto   entry  = deep_result_entry(12);
    const Placed placed = place({entry.serialize_canonical()});
    CommandEntryMemo memo(kRoomyBudget);
    ASSERT_EQ(describe(decode_at(placed, &memo, RecordLimits{24})), describe(entry));
    ASSERT_EQ(describe(decode_at(placed, &memo, RecordLimits{23})), describe(entry));
    auto stats = memo.stats_for_testing();
    EXPECT_EQ(stats.built, 2U) << "the two bounds keep a value each";
    EXPECT_EQ(stats.hits, 0U);
    EXPECT_EQ(stats.entries, 2U);
    for (std::size_t bound = 1; bound <= 24; ++bound) {
        const RecordLimits limits{bound};
        EXPECT_EQ(outcome_of([&] { return decode_at(placed, &memo, limits); }),
                  outcome_of([&] { return decode_at(placed, nullptr, limits); }))
            << "bound " << bound;
    }
}

TEST(RecordV3DecodeMemo, ABudgetBelowOneEntryKeepsNothingAndEveryDecodeStillGivesTheValue) {
    const auto   entry  = join_entry(8);
    const Placed placed = place({entry.serialize_canonical()});
    const std::size_t charge = charge_of(placed);
    ASSERT_GT(charge, entry.serialize_canonical().size()) << "an entry is charged at least its canonical text";
    CommandEntryMemo memo(charge - 1);
    reset_typed_command_entry_builds_for_testing();
    for (int i = 0; i < 3; ++i) EXPECT_EQ(describe(decode_at(placed, &memo)), describe(entry));
    EXPECT_EQ(typed_command_entry_builds_for_testing(entry.id()), 3U);
    const auto stats = memo.stats_for_testing();
    EXPECT_EQ(stats.entries, 0U);
    EXPECT_EQ(stats.bytes, 0U);
    EXPECT_EQ(stats.hits, 0U);

    CommandEntryMemo none(0);
    EXPECT_EQ(describe(decode_at(placed, &none)), describe(entry));
    EXPECT_EQ(none.stats_for_testing().built, 0U) << "a memo without a budget is not consulted";
}

TEST(RecordV3DecodeMemo, WithRoomForTwoEntriesTheLeastRecentlyUsedOneLeaves) {
    const auto a = tagged_join('a');
    const auto b = tagged_join('b');
    const auto c = tagged_join('c');
    const Placed pa = place({a.serialize_canonical()});
    const Placed pb = place({b.serialize_canonical()});
    const Placed pc = place({c.serialize_canonical()});
    const std::size_t charge = charge_of(pa);
    ASSERT_EQ(charge_of(pb), charge);
    ASSERT_EQ(charge_of(pc), charge);
    CommandEntryMemo memo(2 * charge + charge - 1);  // room for two, not three
    reset_typed_command_entry_builds_for_testing();
    (void)decode_at(pa, &memo);
    (void)decode_at(pb, &memo);
    (void)decode_at(pa, &memo);  // a is now the more recently used
    (void)decode_at(pc, &memo);  // b leaves
    auto stats = memo.stats_for_testing();
    EXPECT_EQ(stats.entries, 2U);
    EXPECT_EQ(stats.bytes, 2 * charge);
    EXPECT_EQ(stats.evicted, 1U);
    EXPECT_EQ(describe(decode_at(pa, &memo)), describe(a));
    EXPECT_EQ(describe(decode_at(pc, &memo)), describe(c));
    EXPECT_EQ(typed_command_entry_builds_for_testing(a.id()), 1U) << "a stayed";
    EXPECT_EQ(typed_command_entry_builds_for_testing(c.id()), 1U) << "c stayed";
    EXPECT_EQ(describe(decode_at(pb, &memo)), describe(b));
    EXPECT_EQ(typed_command_entry_builds_for_testing(b.id()), 2U) << "b had left and is built again";
    stats = memo.stats_for_testing();
    EXPECT_EQ(stats.entries, 2U);
    EXPECT_LE(stats.bytes, memo.budget_bytes());
}

TEST(RecordV3DecodeMemo, AValueTheMemoHandsOutCannotChangeWhatALaterDecodeGives) {
    static_assert(std::is_same_v<decltype(std::declval<const ProgramJavaScriptCommandJournalEntry&>().command()),
                                 const JavaScriptCommand&>,
                  "the command of a held entry is reached as const only");
    CommandEntryMemo memo(kRoomyBudget);
    {
        const auto   entry  = record_v3_cases::command_entry(1, true);
        const Placed placed = place({entry.serialize_canonical()});
        ProgramJavaScriptCommandJournalEntry copy = decode_at(placed, &memo);
        std::optional<json> result = copy.terminal_result();
        ASSERT_TRUE(result.has_value());
        (*result)["value"] = "changed";
        json command = copy.command().to_json();
        command["arguments"]["name"] = "changed";
        copy = join_entry(2);
        EXPECT_EQ(describe(decode_at(placed, &memo)), describe(entry));
    }
    {
        const auto   entry  = record_v3_cases::command_settled_entry();
        const Placed placed = place({entry.serialize_canonical()});
        const ProgramJavaScriptCommandJournalEntry held = decode_at(placed, &memo);
        std::optional<json> settled = held.settled_members();
        ASSERT_TRUE(settled.has_value());
        (*settled)["root.join.0"] = "changed";
        json command = held.command().to_json();
        command["arguments"]["members"] = json::array();
        command["arguments"]["mode"]    = "race";
        EXPECT_EQ(describe(decode_at(placed, &memo)), describe(entry));
        EXPECT_EQ(describe(held), describe(entry)) << "the value handed out did not change either";
    }
    EXPECT_EQ(memo.stats_for_testing().hits, 2U);
}

// A decode the memo answers rebuilds the entry from its stored tuple and verifies its own id as one without the memo.
TEST(RecordV3DecodeMemo, ADecodeTheMemoAnswersStillRebuildsAndVerifiesTheEntry) {
    const auto   entry  = join_entry(8);
    const Placed placed = place({entry.serialize_canonical()});
    const EntryRef at   = placed.refs.back();
    CommandEntryMemo memo(kRoomyBudget);
    (void)decode_at(placed, &memo);

    TransactionDecoder plain = decoder_of(placed);
    reset_v3_work_counts();
    (void)decode_typed_command_journal_entry(plain, at.segment, at.index, nullptr);
    const std::uint64_t plain_decodes = plain.entry_decode_count();

    TransactionDecoder held = decoder_of(placed);
    reset_v3_work_counts();
    EXPECT_EQ(describe(decode_typed_command_journal_entry(held, at.segment, at.index, &memo)), describe(entry));
    EXPECT_EQ(memo.stats_for_testing().hits, 1U);
    EXPECT_EQ(held.entry_decode_count(), plain_decodes) << "the stored tuple was decoded for the rebuild";
    EXPECT_GE(v3_identity_hash_count(), 1U) << "the own id was computed for the verification";
}

// ---- What a held entry is charged ----

constexpr std::size_t kManyNumbers = 4096;

json zeros(std::size_t count) {
    json numbers = json::array();
    for (std::size_t i = 0; i < count; ++i) numbers.push_back(0);
    return numbers;
}

// A completed call whose result holds `count` zeros: its canonical text takes about two bytes a number, while the JSON
// document the value keeps for the result takes a value node for each.
ProgramJavaScriptCommandJournalEntry numbers_in_result(std::size_t count, std::uint64_t sequence = 2) {
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        sequence, record_v3_cases::digest('b'), 1,
        JavaScriptCommand::call_core("journal:golden", "main", json{{"input", 1}}), record_v3_cases::digest('8'),
        json{{"status", "completed"}, {"value", zeros(count)}}});
}

// A pending checkpoint whose value holds `count` zeros, in the JSON document the value keeps for the command.
ProgramJavaScriptCommandJournalEntry numbers_in_arguments(std::size_t count, std::uint64_t sequence = 2) {
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        sequence, record_v3_cases::digest('b'), 1, JavaScriptCommand::checkpoint("journal:golden", zeros(count)),
        std::nullopt, std::nullopt});
}

struct ManyNumbersShape {
    const char* name;
    ProgramJavaScriptCommandJournalEntry (*make)(std::size_t, std::uint64_t);
};

constexpr std::array<ManyNumbersShape, 2> kManyNumbersShapes{{{"result", &numbers_in_result},
                                                               {"arguments", &numbers_in_arguments}}};

// The bytes an entry is charged cover the JSON values its typed value keeps, one value node each, beside its text.
TEST(RecordV3DecodeMemo, AnEntryIsChargedAtLeastTheJsonValuesItsValueKeeps) {
    for (const ManyNumbersShape& shape : kManyNumbersShapes) {
        SCOPED_TRACE(shape.name);
        const auto   entry  = shape.make(kManyNumbers, 2);
        const Placed placed = place({entry.serialize_canonical()});
        CommandEntryMemo memo(kRoomyBudget);
        ASSERT_EQ(describe(decode_at(placed, &memo)), describe(entry));
        const auto        stats      = memo.stats_for_testing();
        const std::size_t text_bytes = entry.serialize_canonical().size();
        const std::size_t value_floor = kManyNumbers * neograph::detail::JsonTree::kNodeStorageBytes + text_bytes;
        RecordProperty(std::string(shape.name) + "_charged_bytes", std::to_string(stats.bytes));
        RecordProperty(std::string(shape.name) + "_text_bytes", std::to_string(text_bytes));
        RecordProperty(std::string(shape.name) + "_value_nodes_and_text_bytes", std::to_string(value_floor));
        ASSERT_EQ(stats.entries, 1U);
        EXPECT_GE(stats.bytes, value_floor) << "charged " << stats.bytes << " bytes for a text of " << text_bytes
                                            << " bytes and " << kManyNumbers << " numbers";
    }
}

// Many entries whose values keep many JSON values each: what the memo holds stays within its budget when every held
// entry is counted at the value nodes it keeps.
TEST(RecordV3DecodeMemo, WhatTheMemoHoldsStaysWithinItsBudgetCountedByTheJsonValuesItsEntriesKeep) {
    constexpr std::size_t kEntries      = 8;
    constexpr std::size_t kNodesOfFour = 4 * kManyNumbers * neograph::detail::JsonTree::kNodeStorageBytes;
    for (const ManyNumbersShape& shape : kManyNumbersShapes) {
        SCOPED_TRACE(shape.name);
        CommandEntryMemo memo(kNodesOfFour);
        for (std::size_t i = 0; i < kEntries; ++i) {
            const auto entry = shape.make(kManyNumbers, 2 + i);
            ASSERT_EQ(describe(decode_at(place({entry.serialize_canonical()}), &memo)), describe(entry));
        }
        const auto stats = memo.stats_for_testing();
        RecordProperty(std::string(shape.name) + "_held_entries", std::to_string(stats.entries));
        RecordProperty(std::string(shape.name) + "_held_bytes", std::to_string(stats.bytes));
        RecordProperty(std::string(shape.name) + "_budget_bytes", std::to_string(memo.budget_bytes()));
        EXPECT_GE(stats.entries, 1U) << "the memo still holds what fits";
        EXPECT_LE(stats.bytes, memo.budget_bytes());
        EXPECT_LE(stats.entries * kManyNumbers * neograph::detail::JsonTree::kNodeStorageBytes, memo.budget_bytes())
            << stats.entries << " entries held, each keeping " << kManyNumbers << " value nodes, against a budget of "
            << memo.budget_bytes() << " bytes (charged " << stats.bytes << ")";
    }
}

// ---- What a refused entry leaves ----

// The canonical text of a command journal entry with a sequence of 0 and the own id of that text: the text is in the
// table's shape, so it rebuilds and its own id verifies, and the typed checks refuse the sequence.
std::string zero_sequence_text() {
    const FormatEntry* format = find_format(kCommandJournalEntryFormat);
    if (format == nullptr) throw std::logic_error("the schema declares no command journal entry format");
    json value = json::object();
    for (const auto& [name, member] : json::parse(record_v3_cases::command_entry(1, true).serialize_canonical()).items()) {
        if (name == "id") continue;
        value[name] = member;
    }
    value["sequence"] = 0;
    value["id"]       = neograph::program::detail::sha256_identity(format->preamble, format->domain,
                                                                   neograph::detail::canonical_json_bytes(value));
    return neograph::detail::canonical_json_bytes(value);
}

// An entry that passes the rebuild and the check of its own id and is then refused by the typed checks is not held:
// a second read of the same bytes is refused again and builds again, beside a value the memo holds.
TEST(RecordV3DecodeMemo, AnEntryTheTypedChecksRefuseIsNotHeldAndIsBuiltAgainOnTheNextRead) {
    const std::string text   = zero_sequence_text();
    const Placed      placed = place({text});
    const EntryRef    at     = placed.refs.back();
    {
        TransactionDecoder decoder = decoder_of(placed);
        ASSERT_NO_THROW((void)decoder.rebuild_and_verify(at.segment, at.index))
            << "the text rebuilds and its own id verifies";
    }
    const std::string without = outcome_of([&] { return decode_at(placed, nullptr); });
    ASSERT_NE(without.rfind("value ", 0), 0U) << "the typed checks refuse the entry: " << without;

    CommandEntryMemo memo(kRoomyBudget);
    const auto       other = join_entry(2);
    ASSERT_EQ(describe(decode_at(place({other.serialize_canonical()}), &memo)), describe(other));
    const std::string id = json::parse(text).at("id").get<std::string>();
    reset_typed_command_entry_builds_for_testing();
    EXPECT_EQ(outcome_of([&] { return decode_at(placed, &memo); }), without);
    EXPECT_EQ(outcome_of([&] { return decode_at(placed, &memo); }), without) << "a second read of the same bytes";
    EXPECT_EQ(typed_command_entry_builds_for_testing(id), 2U) << "each read built the entry: nothing was held for it";
    const auto stats = memo.stats_for_testing();
    EXPECT_EQ(stats.entries, 1U) << "the memo holds the other entry only";
    EXPECT_EQ(stats.hits, 0U);
    EXPECT_EQ(stats.built, 1U) << "only the other entry's value was offered to the memo";
}

// ---- What a decode costs the memo ----

// An entry whose text alone does not fit the budget beside its node is never held: its decode computes no key.
TEST(RecordV3DecodeMemo, AnEntryWhoseTextAloneExceedsTheBudgetCostsNoDigest) {
    const auto   entry  = join_entry(8);
    const Placed placed = place({entry.serialize_canonical()});
    CommandEntryMemo small(entry.serialize_canonical().size());
    for (int i = 0; i < 2; ++i) EXPECT_EQ(describe(decode_at(placed, &small)), describe(entry));
    const auto stats = small.stats_for_testing();
    EXPECT_EQ(stats.entries, 0U);
    EXPECT_EQ(stats.digests, 0U) << "no key was computed for an entry the memo cannot hold";

    CommandEntryMemo roomy(kRoomyBudget);
    for (int i = 0; i < 2; ++i) EXPECT_EQ(describe(decode_at(placed, &roomy)), describe(entry));
    EXPECT_EQ(roomy.stats_for_testing().digests, 2U) << "a memo that can hold the entry computes its key every decode";
}

// An entry the budget removes is released once the memo's lock is let go, not while it is held.
TEST(RecordV3DecodeMemo, AnEntryTheBudgetRemovesIsReleasedAfterTheMemosLockIsLetGo) {
    const Placed      pa     = place({tagged_join('a').serialize_canonical()});
    const Placed      pb     = place({tagged_join('b').serialize_canonical()});
    const std::size_t charge = charge_of(pa);
    ASSERT_EQ(charge_of(pb), charge);
    CommandEntryMemo memo(charge + charge - 1);  // room for one
    (void)decode_at(pa, &memo);
    const std::uint64_t before = memo_entries_released_under_lock_for_testing();
    (void)decode_at(pb, &memo);
    EXPECT_EQ(memo.stats_for_testing().evicted, 1U);
    EXPECT_EQ(memo_entries_released_under_lock_for_testing(), before)
        << "the entry that left was released while the memo's lock was held";
}

}  // namespace
}  // namespace neograph::program::detail::record_v3
