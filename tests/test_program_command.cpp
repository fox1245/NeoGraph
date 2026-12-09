#include <neograph/program/command.h>
#include <neograph/program/command_journal.h>

#include "canonical_json.h"
#include "record_v3_typed.h"
#include "run_control.h"

#include <gtest/gtest.h>

#include <limits>
#include <string>
#include <utility>

namespace neograph::program {
namespace {

TEST(JavaScriptCommandTest, FactoriesProduceClosedVersionedCanonicalValues) {
    const auto call = JavaScriptCommand::call_core(
        "main:1", "main", json{{"requested", "draft"}});
    const auto encoded = call.to_json();
    EXPECT_EQ(encoded,
              (json{{"protocol_version", 1},
                    {"kind", "call_core"},
                    {"import_slot", JAVASCRIPT_IMPORT_SLOT_CALL_CORE},
                    {"source_site", "main:1"},
                    {"arguments", json{{"name", "main"},
                                         {"input", json{{"requested", "draft"}}}}}}));
    EXPECT_EQ(JavaScriptCommand::from_json(encoded), call);

    const auto group = JavaScriptCommand::join(
        "main:2", "quorum",
        {call, JavaScriptCommand::emit("main:3", json{{"status", "ready"}})}, 1);
    EXPECT_EQ(group.kind(), JavaScriptCommandKind::Join);
    EXPECT_EQ(group.import_slot(), JAVASCRIPT_IMPORT_SLOT_JOIN);
    EXPECT_EQ(JavaScriptCommand::from_json(group.to_json()), group);
}

TEST(JavaScriptCommandTest, RejectsUnknownAndMissingProtocolFields) {
    auto encoded = JavaScriptCommand::call_core("main:1", "main", json::object()).to_json();
    encoded["unexpected"] = true;
    EXPECT_THROW((void)JavaScriptCommand::from_json(encoded), std::invalid_argument);

    encoded = JavaScriptCommand::call_core("main:1", "main", json::object()).to_json();
    encoded["source_site"] = nullptr;
    EXPECT_THROW((void)JavaScriptCommand::from_json(encoded), std::invalid_argument);

    encoded = JavaScriptCommand::call_core("main:1", "main", json::object()).to_json();
    encoded["protocol_version"] = 2;
    EXPECT_THROW((void)JavaScriptCommand::from_json(encoded), std::invalid_argument);

    encoded = JavaScriptCommand::call_core("main:1", "main", json::object()).to_json();
    encoded["kind"] = "not_a_command";
    EXPECT_THROW((void)JavaScriptCommand::from_json(encoded), std::invalid_argument);
}

TEST(JavaScriptCommandTest, RejectsNonCanonicalAndForgedNestedMembers) {
    auto encoded = JavaScriptCommand::emit("main:1", json::object()).to_json();
    encoded["arguments"]["value"] = std::numeric_limits<double>::quiet_NaN();
    EXPECT_THROW((void)JavaScriptCommand::from_json(encoded), std::invalid_argument);

    encoded = JavaScriptCommand::join(
                  "main:1", "all",
                  {JavaScriptCommand::call_core("main:2", "main", json::object())})
                  .to_json();
    encoded["arguments"]["members"][0]["kind"] = "call_core";
    encoded["arguments"]["members"][0]["unexpected"] = true;
    EXPECT_THROW((void)JavaScriptCommand::from_json(encoded), std::invalid_argument);

    EXPECT_THROW((void)JavaScriptCommand::cancel_scope("main:1", "", "reason"),
                 std::invalid_argument);
    const auto capability = JavaScriptCommand::host_capability("main:1", 42, json::object());
    EXPECT_EQ(capability.kind(), JavaScriptCommandKind::HostCapability);
    EXPECT_EQ(capability.import_slot(), 42U);
    EXPECT_EQ(JavaScriptCommand::from_json(capability.to_json()), capability);
}

TEST(JavaScriptCommandTest, RejectsStructuredDepthBeforeRecursiveDecoding) {
    json encoded = JavaScriptCommand::call_core("main:leaf", "main", json::object()).to_json();
    for (std::size_t depth = 1; depth <= JAVASCRIPT_COMMAND_MAX_STRUCTURED_DEPTH; ++depth) {
        encoded = json{{"protocol_version", JAVASCRIPT_COMMAND_PROTOCOL_VERSION},
                       {"kind", "await"},
                       {"import_slot", JAVASCRIPT_IMPORT_SLOT_AWAIT},
                       {"source_site", "main:await"},
                       {"arguments", json{{"command", std::move(encoded)}}}};
    }

    try {
        (void)JavaScriptCommand::from_json(encoded);
        FAIL() << "expected structured-depth rejection";
    } catch (const std::invalid_argument& error) {
        EXPECT_STREQ(error.what(), "JavaScript command exceeds maximum structured nesting depth");
    }
}

TEST(JavaScriptCommandTest, RejectsAggregateJoinMembersBeforeRecursiveDecoding) {
    const auto leaf = JavaScriptCommand::call_core("main:leaf", "main", json::object()).to_json();
    json       members = json::array();
    for (std::size_t index = 0; index < JAVASCRIPT_COMMAND_MAX_AGGREGATE_MEMBERS; ++index)
        members.push_back(leaf);
    const json encoded{{"protocol_version", JAVASCRIPT_COMMAND_PROTOCOL_VERSION},
                       {"kind", "join"},
                       {"import_slot", JAVASCRIPT_IMPORT_SLOT_JOIN},
                       {"source_site", "main:join"},
                       {"arguments", json{{"mode", "all"}, {"members", std::move(members)}}}};

    try {
        (void)JavaScriptCommand::from_json(encoded);
        FAIL() << "expected aggregate-member rejection";
    } catch (const std::invalid_argument& error) {
        EXPECT_STREQ(error.what(), "JavaScript command exceeds maximum aggregate member count");
    }
}

TEST(JavaScriptCommandTest, AwaitAndJoinMatchFromJsonValidationAndLimits) {
    const auto leaf_a = JavaScriptCommand::call_core("main:a", "echo", json{{"x", 1}});
    const auto leaf_b = JavaScriptCommand::spawn("main:b", "worker", json{{"y", 2}});

    const auto awaited = JavaScriptCommand::await("main:await", leaf_a, 250);
    const auto awaited_roundtrip = JavaScriptCommand::from_json(awaited.to_json());
    EXPECT_EQ(awaited, awaited_roundtrip);
    EXPECT_EQ(detail::JavaScriptCommandAccess::held_bytes(awaited),
              detail::JavaScriptCommandAccess::held_bytes(awaited_roundtrip));

    const auto joined = JavaScriptCommand::join(
        "main:join", "quorum", {leaf_a, leaf_b}, 1, 2, "collect");
    const auto joined_roundtrip = JavaScriptCommand::from_json(joined.to_json());
    EXPECT_EQ(joined, joined_roundtrip);
    EXPECT_EQ(detail::JavaScriptCommandAccess::held_bytes(joined),
              detail::JavaScriptCommandAccess::held_bytes(joined_roundtrip));

    JavaScriptCommand deep = leaf_a;
    for (std::size_t depth = 1; depth < JAVASCRIPT_COMMAND_MAX_STRUCTURED_DEPTH; ++depth) {
        deep = JavaScriptCommand::await("main:nest:" + std::to_string(depth), std::move(deep));
    }
    EXPECT_EQ(JavaScriptCommand::from_json(deep.to_json()), deep);
    try {
        (void)JavaScriptCommand::await("main:too-deep", deep);
        FAIL() << "expected structured-depth rejection from await()";
    } catch (const std::invalid_argument& error) {
        EXPECT_STREQ(error.what(), "JavaScript command exceeds maximum structured nesting depth");
    }
    try {
        (void)JavaScriptCommand::join("main:join-too-deep", "all", {deep, leaf_b});
        FAIL() << "expected structured-depth rejection from join()";
    } catch (const std::invalid_argument& error) {
        EXPECT_STREQ(error.what(), "JavaScript command exceeds maximum structured nesting depth");
    }

    std::vector<JavaScriptCommand> too_many;
    too_many.reserve(JAVASCRIPT_COMMAND_MAX_AGGREGATE_MEMBERS);
    for (std::size_t i = 0; i < JAVASCRIPT_COMMAND_MAX_AGGREGATE_MEMBERS; ++i) {
        too_many.push_back(leaf_a);
    }
    try {
        (void)JavaScriptCommand::join("main:too-many", "all", std::move(too_many));
        FAIL() << "expected aggregate-member rejection from join()";
    } catch (const std::invalid_argument& error) {
        EXPECT_STREQ(error.what(), "JavaScript command exceeds maximum aggregate member count");
    }

    EXPECT_THROW((void)JavaScriptCommand::join("main:bad-mode", "", {leaf_a}), std::invalid_argument);
    EXPECT_THROW((void)JavaScriptCommand::join("main:bad-race", "race", {leaf_a}), std::invalid_argument);
    EXPECT_THROW((void)JavaScriptCommand::join("main:bad-quorum", "quorum", {leaf_a}, 2), std::invalid_argument);
    EXPECT_THROW((void)JavaScriptCommand::join("main:bad-req", "all", {leaf_a}, 1), std::invalid_argument);
    EXPECT_THROW((void)JavaScriptCommand::join("main:bad-policy", "all", {leaf_a}, 0, 0, "invalid"),
                 std::invalid_argument);

    json bad_unknown = leaf_a.to_json();
    bad_unknown["unexpected"] = 1;
    EXPECT_THROW((void)JavaScriptCommand::from_json(bad_unknown), std::invalid_argument);
}

TEST(JavaScriptCommandTest, AwaitAndJoinRejectOuterJsonDepthAndByteLimits) {
    const auto make_nested = [](std::size_t total_depth) {
        json current = 1;
        for (std::size_t depth = 1; depth < total_depth; ++depth) {
            current = json{{"k", std::move(current)}};
        }
        return current;
    };

    const auto leaf_252 = JavaScriptCommand::emit("main:d252", make_nested(252));
    const auto leaf_253 = JavaScriptCommand::emit("main:d253", make_nested(253));
    const auto leaf_254 = JavaScriptCommand::emit("main:d254", make_nested(254));

    EXPECT_NO_THROW((void)JavaScriptCommand::await("main:await-253", leaf_253));
    try {
        (void)JavaScriptCommand::await("main:await-254", leaf_254);
        FAIL() << "expected JsonLimitExceeded(Depth) from await()";
    } catch (const neograph::detail::JsonLimitExceeded& error) {
        EXPECT_EQ(error.limit(), neograph::detail::JsonLimit::Depth);
    }

    EXPECT_NO_THROW((void)JavaScriptCommand::join("main:join-252", "all", {leaf_252}));
    try {
        (void)JavaScriptCommand::join("main:join-253", "all", {leaf_253});
        FAIL() << "expected JsonLimitExceeded(Depth) from join()";
    } catch (const neograph::detail::JsonLimitExceeded& error) {
        EXPECT_EQ(error.limit(), neograph::detail::JsonLimit::Depth);
    }

    const auto near_max_leaf = JavaScriptCommand::emit(
        "main:near-max", json(std::string(neograph::detail::MAX_JSON_BYTES - 32u, 'a')));
    try {
        (void)JavaScriptCommand::await("main:await-over-bytes", near_max_leaf);
        FAIL() << "expected JsonLimitExceeded(Bytes) from await()";
    } catch (const neograph::detail::JsonLimitExceeded& error) {
        EXPECT_EQ(error.limit(), neograph::detail::JsonLimit::Bytes);
    }

    const auto five_mb_leaf =
        JavaScriptCommand::emit("main:5mb", json(std::string(5u * 1024u * 1024u, 'b')));
    try {
        (void)JavaScriptCommand::join(
            "main:join-over-bytes", "all",
            {five_mb_leaf, five_mb_leaf, five_mb_leaf, five_mb_leaf});
        FAIL() << "expected JsonLimitExceeded(Bytes) from join()";
    } catch (const neograph::detail::JsonLimitExceeded& error) {
        EXPECT_EQ(error.limit(), neograph::detail::JsonLimit::Bytes);
    }

    const auto ten_mb_leaf =
        JavaScriptCommand::emit("main:10mb", json(std::string(10u * 1024u * 1024u, 'c')));
    try {
        (void)JavaScriptCommand::join("main:join-oom-guard", "all",
                                      std::vector<JavaScriptCommand>(100, ten_mb_leaf));
        FAIL() << "expected JsonLimitExceeded(Bytes) before OOM allocation in join()";
    } catch (const neograph::detail::JsonLimitExceeded& error) {
        EXPECT_EQ(error.limit(), neograph::detail::JsonLimit::Bytes);
    }

    try {
        (void)JavaScriptCommand::join("", "all", {five_mb_leaf, five_mb_leaf, five_mb_leaf, five_mb_leaf});
        FAIL() << "expected empty source_site validation before byte-limit refusal";
    } catch (const std::invalid_argument& error) {
        EXPECT_EQ(dynamic_cast<const neograph::detail::JsonLimitExceeded*>(&error), nullptr);
    }
    try {
        (void)JavaScriptCommand::join("main:bad-mode-over", "invalid", {ten_mb_leaf, ten_mb_leaf});
        FAIL() << "expected mode validation before byte-limit refusal";
    } catch (const std::invalid_argument& error) {
        EXPECT_EQ(dynamic_cast<const neograph::detail::JsonLimitExceeded*>(&error), nullptr);
    }

    const auto big_site_10mb =
        JavaScriptCommand::emit(std::string(10u * 1024u * 1024u, 's'), json(1));
    try {
        (void)JavaScriptCommand::join("main:join-big-site-oom", "all",
                                      std::vector<JavaScriptCommand>(100, big_site_10mb));
        FAIL() << "expected JsonLimitExceeded(Bytes) before OOM allocation from large source_site";
    } catch (const neograph::detail::JsonLimitExceeded& error) {
        EXPECT_EQ(error.limit(), neograph::detail::JsonLimit::Bytes);
    }

    const auto big_site_await_leaf =
        JavaScriptCommand::emit(std::string(neograph::detail::MAX_JSON_BYTES - 16u, 's'), json(1));
    try {
        (void)JavaScriptCommand::await("main:await-big-site", big_site_await_leaf);
        FAIL() << "expected JsonLimitExceeded(Bytes) from large child source_site in await()";
    } catch (const neograph::detail::JsonLimitExceeded& error) {
        EXPECT_EQ(error.limit(), neograph::detail::JsonLimit::Bytes);
    }

    try {
        (void)JavaScriptCommand::await("", near_max_leaf);
        FAIL() << "expected empty source_site validation before byte-limit refusal in await()";
    } catch (const std::invalid_argument& error) {
        EXPECT_EQ(dynamic_cast<const neograph::detail::JsonLimitExceeded*>(&error), nullptr);
    }
    try {
        (void)JavaScriptCommand::join("", "all", {leaf_253});
        FAIL() << "expected empty source_site validation before depth-limit refusal in join()";
    } catch (const std::invalid_argument& error) {
        EXPECT_EQ(dynamic_cast<const neograph::detail::JsonLimitExceeded*>(&error), nullptr);
    }
    try {
        (void)JavaScriptCommand::join("main:bad-mode-depth", "invalid", {leaf_253});
        FAIL() << "expected mode validation before depth-limit refusal in join()";
    } catch (const std::invalid_argument& error) {
        EXPECT_EQ(dynamic_cast<const neograph::detail::JsonLimitExceeded*>(&error), nullptr);
    }

    const auto near_max_ok_leaf = JavaScriptCommand::emit(
        "main:near-max-ok", json(std::string(neograph::detail::MAX_JSON_BYTES - 4096u, 'x')));
    EXPECT_NO_THROW((void)JavaScriptCommand::await("main:await-near-max-ok", near_max_ok_leaf));
    EXPECT_NO_THROW(
        (void)JavaScriptCommand::join("main:join-near-max-ok", "all", {near_max_ok_leaf}));
}

TEST(JavaScriptCommand, MemoizedCanonicalAndJournalEntryParity) {
    const auto call = JavaScriptCommand::call_core(
        "site\"\\call한글", "core\"\\name", json{{"k", 1}, {"a", "αβ\n\"quoted\""}});
    const auto spawn = JavaScriptCommand::spawn(
        "site\"\\spawn", "child\"\\bind", json{{"n", 42}, {"arr", {1, 2, 3}}});
    const auto emit = JavaScriptCommand::emit("site/emit", json{{"flag", true}});
    const auto cp   = JavaScriptCommand::checkpoint("site/cp", json{{"v", {1, 2}}});
    const auto cancel =
        JavaScriptCommand::cancel_scope("site/cancel", "current", "why\\reason\"1\"");
    const auto hc = JavaScriptCommand::host_capability("site/hc", 7, json{{"x", "y"}});

    const auto awaited_timed  = JavaScriptCommand::await("site\"\\await", call, 250);
    const auto awaited_notime = JavaScriptCommand::await("site/await-notime", spawn);
    const auto joined_quorum  = JavaScriptCommand::join(
        "site\"\\join한글", "quorum", {awaited_timed, emit, cp}, 2, 2, "collect");
    const auto joined_race =
        JavaScriptCommand::join("site/race", "race", {awaited_notime, cancel, hc});

    for (const auto& cmd : {call, spawn, emit, cp, cancel, hc, awaited_timed, awaited_notime,
                            joined_quorum, joined_race}) {
        const auto expected_canon = detail::canonical_json_bytes(cmd.to_json());
        const auto expected_args  = detail::canonical_json_bytes(cmd.arguments());
        EXPECT_EQ(detail::JavaScriptCommandAccess::canonical_bytes(cmd), expected_canon);
        EXPECT_EQ(detail::JavaScriptCommandAccess::arguments_canonical_bytes(cmd), expected_args);

        const auto roundtrip = JavaScriptCommand::from_json(cmd.to_json());
        EXPECT_EQ(roundtrip, cmd);
        EXPECT_EQ(detail::JavaScriptCommandAccess::canonical_bytes(roundtrip), expected_canon);
        EXPECT_EQ(detail::JavaScriptCommandAccess::arguments_canonical_bytes(roundtrip),
                  expected_args);
        EXPECT_EQ(detail::JavaScriptCommandAccess::held_bytes(roundtrip),
                  detail::JavaScriptCommandAccess::held_bytes(cmd));
    }

    const std::string escaped_bundle = "bundle\"utf8\n\t";
    const auto        expected_escaped_eff = detail::sha256_identity(
        "program-javascript-command-effect/v1",
        detail::canonical_json_bytes(json{{"bundle_id", escaped_bundle},
                                          {"command_ordinal", 7ULL},
                                          {"command", joined_quorum.to_json()}}));
    EXPECT_EQ(detail::javascript_command_effect_identity(escaped_bundle, 7ULL, joined_quorum),
              expected_escaped_eff);

    const std::string bundle_sha = "sha256:" + std::string(64, 'a');
    const auto        eff        = detail::javascript_command_effect_identity(bundle_sha, 7ULL, joined_quorum);
    const auto        ref_eff    = detail::sha256_identity(
        "program-javascript-command-effect/v1",
        detail::canonical_json_bytes(json{{"bundle_id", bundle_sha},
                                          {"command_ordinal", 7ULL},
                                          {"command", joined_quorum.to_json()}}));
    EXPECT_EQ(eff, ref_eff);

    const ProgramJavaScriptCommandJournalEntry pending_entry(
        ProgramJavaScriptCommandJournalEntryData{
            1ULL,
            bundle_sha,
            7ULL,
            joined_quorum,
            eff,
            std::nullopt,
            json{{"root.javascript.7/member/1", json{{"status", "completed"}, {"output", 1}}}},
            json{{"root.javascript.7/member/0", 1700000000123ULL}}});
    const auto pending_rt =
        ProgramJavaScriptCommandJournalEntry::parse(pending_entry.serialize_canonical());
    EXPECT_EQ(pending_rt.id(), pending_entry.id());
    EXPECT_EQ(pending_rt.coordinate_id(), pending_entry.coordinate_id());
    EXPECT_EQ(pending_rt.serialize_canonical(), pending_entry.serialize_canonical());
    EXPECT_EQ(detail::CommandJournalEntryAccess::held_bytes(pending_rt),
              detail::CommandJournalEntryAccess::held_bytes(pending_entry));

    const ProgramJavaScriptCommandJournalEntry completed_entry(
        ProgramJavaScriptCommandJournalEntryData{
            2ULL,
            bundle_sha,
            7ULL,
            joined_quorum,
            eff,
            json{{"status", "completed"}, {"output", json{{"ok", true}}}}});
    const auto completed_rt =
        ProgramJavaScriptCommandJournalEntry::parse(completed_entry.serialize_canonical());
    EXPECT_EQ(completed_rt.id(), completed_entry.id());
    EXPECT_EQ(completed_rt.coordinate_id(), completed_entry.coordinate_id());
    EXPECT_EQ(completed_rt.serialize_canonical(), completed_entry.serialize_canonical());
    EXPECT_EQ(detail::CommandJournalEntryAccess::held_bytes(completed_rt),
              detail::CommandJournalEntryAccess::held_bytes(completed_entry));
}

TEST(JavaScriptCommand, MemoizedStructureAccessorsAndWorkCounts) {
    const auto leaf0 = JavaScriptCommand::call_core("main:leaf0", "core", json{{"i", 0}});
    const auto leaf1 = JavaScriptCommand::call_core("main:leaf1", "core", json{{"i", 1}});
    const auto leaf2 = JavaScriptCommand::spawn("main:leaf2", "child", json{{"i", 2}});
    const auto leaf3 = JavaScriptCommand::emit("main:leaf3", json{{"i", 3}});
    JavaScriptCommand deep =
        JavaScriptCommand::join("main:join", "all", {leaf0, leaf1, leaf2, leaf3});
    for (int depth = 0; depth < 30; ++depth) {
        deep = JavaScriptCommand::await("main:d" + std::to_string(depth), std::move(deep));
    }

    EXPECT_EQ(detail::JavaScriptCommandAccess::structured_depth(deep), 32U);
    EXPECT_EQ(detail::JavaScriptCommandAccess::tree_size(deep), 35U);

    const JavaScriptCommand* cursor = &deep;
    for (int depth = 0; depth < 30; ++depth) {
        ASSERT_EQ(cursor->kind(), JavaScriptCommandKind::Await);
        cursor = detail::JavaScriptCommandAccess::await_child(*cursor);
        ASSERT_NE(cursor, nullptr);
    }
    ASSERT_EQ(cursor->kind(), JavaScriptCommandKind::Join);
    const auto& members = detail::JavaScriptCommandAccess::join_members(*cursor);
    ASSERT_EQ(members.size(), 4U);
    EXPECT_EQ(detail::JavaScriptCommandAccess::await_child(*cursor), nullptr);
    EXPECT_EQ(detail::JavaScriptCommandAccess::arguments_ref(*cursor).at("mode"), json("all"));

    const ProgramJavaScriptCommandJournalEntry entry(ProgramJavaScriptCommandJournalEntryData{
        1ULL, "sha256:" + std::string(64, 'b'), 1ULL, deep, std::nullopt, std::nullopt});

#if defined(NEOGRAPH_PROGRAM_TESTING)
    const auto before = detail::v3_work_counts();
#endif
    std::size_t total_len = 0;
    for (int i = 0; i < 50; ++i) {
        total_len += detail::JavaScriptCommandAccess::canonical_bytes(deep).size();
        total_len += detail::JavaScriptCommandAccess::arguments_canonical_bytes(deep).size();
        total_len += entry.serialize_canonical().size();
    }
    EXPECT_GT(total_len, 0U);
#if defined(NEOGRAPH_PROGRAM_TESTING)
    const auto after = detail::v3_work_counts();
    EXPECT_EQ(after.canonicalisations, before.canonicalisations);
    EXPECT_EQ(after.identity_hashes, before.identity_hashes);
#endif
}

TEST(JavaScriptCommand, UnderflowGuardInCommandJsonCharge) {
    const auto huge_site_leaf = JavaScriptCommand::emit(
        std::string(neograph::detail::MAX_JSON_BYTES - 60u, 's'), json(1));
    try {
        (void)JavaScriptCommand::await("main:await-underflow-guard", huge_site_leaf);
        FAIL() << "expected JsonLimitExceeded(Bytes) from huge child source_site";
    } catch (const neograph::detail::JsonLimitExceeded& error) {
        EXPECT_EQ(error.limit(), neograph::detail::JsonLimit::Bytes);
    }
}

TEST(JavaScriptCommand, EffectIdentityEnforcesDepthAndByteLimits) {
    const auto make_nested = [](std::size_t total_depth) {
        json current = 1;
        for (std::size_t depth = 1; depth < total_depth; ++depth) {
            current = json{{"k", std::move(current)}};
        }
        return current;
    };
    const auto make_nested_array = [](std::size_t total_depth) {
        json current = 1;
        for (std::size_t depth = 1; depth < total_depth; ++depth) {
            current = json::array({std::move(current)});
        }
        return current;
    };

    const std::string bundle_id = "sha256:" + std::string(64, 'a');
    const auto        leaf_250  = JavaScriptCommand::emit("main:d250", make_nested(250));
    const auto        leaf_251  = JavaScriptCommand::emit("main:d251", make_nested(251));
    const auto        leaf_252  = JavaScriptCommand::emit("main:d252", make_nested(252));
    const auto        leaf_253  = JavaScriptCommand::emit("main:d253", make_nested(253));
    const auto        leaf_254  = JavaScriptCommand::emit("main:d254", make_nested(254));
    const auto        await_251 = JavaScriptCommand::await("main:await-251", leaf_251, 5000);
    const auto        join_250  = JavaScriptCommand::join("main:join-250", "quorum", {leaf_250}, 1, 1, "collect");
    const auto        await_253 = JavaScriptCommand::await("main:await-253", leaf_253);
    const auto        join_252  = JavaScriptCommand::join("main:join-252", "all", {leaf_252});

    const auto legacy_digest = [&](std::string_view b_id, const JavaScriptCommand& cmd) {
        return detail::sha256_identity(
            "program-javascript-command-effect/v1",
            detail::canonical_json_bytes(json{{"bundle_id", std::string(b_id)},
                                              {"command", cmd.to_json()},
                                              {"command_ordinal", 1ULL}}));
    };
    const auto legacy_limit = [&](std::string_view b_id, const JavaScriptCommand& cmd) {
        try {
            (void)legacy_digest(b_id, cmd);
        } catch (const neograph::detail::JsonLimitExceeded& error) {
            return error.limit();
        }
        ADD_FAILURE() << "expected legacy canonical_json_bytes to throw JsonLimitExceeded";
        return neograph::detail::JsonLimit::Depth;
    };

    for (const auto& ok_cmd : {leaf_253, await_251, join_250}) {
        EXPECT_EQ(detail::javascript_command_effect_identity(bundle_id, 1ULL, ok_cmd),
                  legacy_digest(bundle_id, ok_cmd));
    }

    for (const auto& too_deep : {leaf_254, await_253, join_252}) {
        try {
            (void)detail::javascript_command_effect_identity(bundle_id, 1ULL, too_deep);
            FAIL() << "expected JsonLimitExceeded(Depth) from javascript_command_effect_identity";
        } catch (const neograph::detail::JsonLimitExceeded& error) {
            EXPECT_EQ(error.limit(), neograph::detail::JsonLimit::Depth);
        }
    }

    for (const std::size_t bundle_len :
         {neograph::detail::MAX_JSON_BYTES, neograph::detail::MAX_JSON_BYTES - 15u}) {
        const std::string huge_bundle(bundle_len, 'x');
        for (const auto& cmd : {leaf_253, leaf_254}) {
            try {
                (void)detail::javascript_command_effect_identity(huge_bundle, 1ULL, cmd);
                FAIL() << "expected JsonLimitExceeded(Bytes) for oversized bundle_id";
            } catch (const neograph::detail::JsonLimitExceeded& error) {
                EXPECT_EQ(error.limit(), neograph::detail::JsonLimit::Bytes);
            }
        }
    }

    const auto near_max_leaf = JavaScriptCommand::emit(
        "main:near-max-wrapper", json(std::string(neograph::detail::MAX_JSON_BYTES - 200u, 'y')));
    try {
        (void)detail::javascript_command_effect_identity(bundle_id, 1ULL, near_max_leaf);
        FAIL() << "expected JsonLimitExceeded(Bytes) for oversized combined effect payload";
    } catch (const neograph::detail::JsonLimitExceeded& error) {
        EXPECT_EQ(error.limit(), neograph::detail::JsonLimit::Bytes);
    }

    const std::string invalid_utf8 = "\xff";
    try {
        (void)detail::javascript_command_effect_identity(invalid_utf8, 1ULL, leaf_254);
        FAIL() << "expected JsonLimitExceeded(Depth) before UTF-8 validation";
    } catch (const neograph::detail::JsonLimitExceeded& error) {
        EXPECT_EQ(error.limit(), neograph::detail::JsonLimit::Depth);
    }
    try {
        (void)detail::javascript_command_effect_identity(invalid_utf8, 1ULL, near_max_leaf);
        FAIL() << "expected JsonLimitExceeded(Bytes) before UTF-8 validation";
    } catch (const neograph::detail::JsonLimitExceeded& error) {
        EXPECT_EQ(error.limit(), neograph::detail::JsonLimit::Bytes);
    }
    try {
        (void)detail::javascript_command_effect_identity(invalid_utf8, 1ULL, leaf_253);
        FAIL() << "expected invalid_argument for invalid UTF-8 bundle_id";
    } catch (const neograph::detail::JsonLimitExceeded&) {
        FAIL() << "did not expect JsonLimitExceeded for 1-byte invalid UTF-8 with leaf_253";
    } catch (const std::invalid_argument&) {
    }

    const auto oversized_deep_emit = JavaScriptCommand::emit(
        std::string(neograph::detail::MAX_JSON_BYTES - 150u, 's'), make_nested_array(254));
    EXPECT_EQ(legacy_limit(bundle_id, oversized_deep_emit), neograph::detail::JsonLimit::Depth);
    try {
        (void)detail::javascript_command_effect_identity(bundle_id, 1ULL, oversized_deep_emit);
        FAIL() << "expected JsonLimitExceeded(Depth) after source_site fits local command charge";
    } catch (const neograph::detail::JsonLimitExceeded& error) {
        EXPECT_EQ(error.limit(), neograph::detail::JsonLimit::Depth);
    }

    const std::string medium_bundle(700u, 'b');
    const auto        big_deep_emit = JavaScriptCommand::emit(
        "main:big-deep",
        json{{"a_big", std::string(neograph::detail::MAX_JSON_BYTES - 700u, 'a')},
             {"z_deep", make_nested_array(253)}});
    EXPECT_EQ(legacy_limit(medium_bundle, big_deep_emit), neograph::detail::JsonLimit::Depth);
    try {
        (void)detail::javascript_command_effect_identity(medium_bundle, 1ULL, big_deep_emit);
        FAIL() << "expected JsonLimitExceeded(Depth) on z_deep before parent payload byte sum";
    } catch (const neograph::detail::JsonLimitExceeded& error) {
        EXPECT_EQ(error.limit(), neograph::detail::JsonLimit::Depth);
    }

    const auto big_shallow_emit = JavaScriptCommand::emit(
        "main:big-shallow",
        json{{"a_big", std::string(neograph::detail::MAX_JSON_BYTES - 700u, 'a')},
             {"z_ok", make_nested_array(252)}});
    EXPECT_EQ(legacy_limit(medium_bundle, big_shallow_emit), neograph::detail::JsonLimit::Bytes);
    try {
        (void)detail::javascript_command_effect_identity(medium_bundle, 1ULL, big_shallow_emit);
        FAIL() << "expected JsonLimitExceeded(Bytes) on combined payload after legal depth";
    } catch (const neograph::detail::JsonLimitExceeded& error) {
        EXPECT_EQ(error.limit(), neograph::detail::JsonLimit::Bytes);
    }

    const std::string control_bundle(3000000u, '\n');
    try {
        (void)detail::javascript_command_effect_identity(control_bundle, 1ULL, leaf_254);
        FAIL() << "expected JsonLimitExceeded(Bytes) for materialized control-escape overflow";
    } catch (const neograph::detail::JsonLimitExceeded& error) {
        EXPECT_EQ(error.limit(), neograph::detail::JsonLimit::Bytes);
    }
}

}  // namespace
}  // namespace neograph::program
