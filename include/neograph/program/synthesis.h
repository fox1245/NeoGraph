/** @file program/synthesis.h @brief Host-owned bounded Program synthesis gateway. */
#pragma once

#include <neograph/program/catalog.h>
#include <neograph/program/compiler.h>
#include <neograph/program/lineage.h>
#include <neograph/program/result.h>
#include <neograph/program/run_record.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace neograph::program {

namespace detail {
class SynthesisAccess;
}  // namespace detail

struct ProgramSynthesisProposalData {
    std::string owner_scope;
    std::string lineage_id;
    std::string parent_run_id;
    std::optional<std::string> instruction_id;
    std::optional<ProgramSource> source;
    std::vector<std::string> requested_capabilities;
    std::vector<std::string> requested_effects;
    RunBudget requested_budget;
    std::int64_t created_at_ms = 0;
};

/** Immutable non-executable request to compile one sealed JavaScript successor. */
class NEOGRAPH_PROGRAM_API ProgramSynthesisProposal final {
public:
    static constexpr std::uint32_t STORAGE_SCHEMA_VERSION = 1;
    static ProgramSynthesisProposal create(ProgramSynthesisProposalData data);
    static ProgramSynthesisProposal parse(std::string_view stored_bytes);

    const ProgramSynthesisProposalData& data() const noexcept;
    const ProgramSource& source() const noexcept;
    const std::string& id() const noexcept;
    std::string serialize_canonical() const;

private:
    friend class detail::SynthesisAccess;
    /// Reads the stored proposal body of @p value.
    static ProgramSynthesisProposal parse_json(const json& value);

    struct Impl;
    explicit ProgramSynthesisProposal(std::shared_ptr<const Impl> impl);
    std::shared_ptr<const Impl> impl_;
};

struct ProgramSynthesisReservationData {
    std::string proposal_id;
    std::string lineage_id;
    std::string source_lineage_head_id;
    std::string reserved_lineage_head_id;
    RunBudget source_remaining;
    RunBudget remaining_after_reservation;
};

/** Host evidence that one nonrenewable dynamic-compile unit was debited. */
class NEOGRAPH_PROGRAM_API ProgramSynthesisReservation final {
public:
    static constexpr std::uint32_t STORAGE_SCHEMA_VERSION = 1;
    static ProgramSynthesisReservation create(ProgramSynthesisReservationData data);
    static ProgramSynthesisReservation parse(std::string_view stored_bytes);

    const ProgramSynthesisReservationData& data() const noexcept;
    const std::string& id() const noexcept;
    std::string serialize_canonical() const;

private:
    friend class detail::SynthesisAccess;
    /// Reads the stored reservation body of @p value.
    static ProgramSynthesisReservation parse_json(const json& value);

    struct Impl;
    explicit ProgramSynthesisReservation(std::shared_ptr<const Impl> impl);
    std::shared_ptr<const Impl> impl_;
};

struct ProgramSynthesisReceiptData {
    std::string proposal_id;
    std::string reservation_id;
    std::string bundle_id;
    std::string program_version_id;
    std::string policy_snapshot_fingerprint;
};

struct ProgramSynthesisSemanticDecision {
    std::string validator_identity;
    std::string contract_identity;
    bool accepted = false;
    json evidence = json::object();
};

struct ProgramSynthesisValidationReceiptData {
    std::string proposal_id;
    std::string reservation_id;
    std::string bundle_id;
    std::string validator_identity;
    std::string contract_identity;
    bool accepted = false;
    std::string evidence_digest;
};

/** Immutable evidence that host-owned semantic validation ran before admission. */
class NEOGRAPH_PROGRAM_API ProgramSynthesisValidationReceipt final {
public:
    static constexpr std::uint32_t STORAGE_SCHEMA_VERSION = 1;
    static ProgramSynthesisValidationReceipt create(ProgramSynthesisValidationReceiptData data);
    static ProgramSynthesisValidationReceipt parse(std::string_view stored_bytes);

    const ProgramSynthesisValidationReceiptData& data() const noexcept;
    const std::string& id() const noexcept;
    std::string serialize_canonical() const;

private:
    struct Impl;
    explicit ProgramSynthesisValidationReceipt(std::shared_ptr<const Impl> impl);
    std::shared_ptr<const Impl> impl_;
};

NEOGRAPH_PROGRAM_API void validate_program_synthesis_validation_evidence(
    const ProgramSynthesisValidationReceipt& receipt,
    const json& evidence);

/** Typed fail-closed result of a completed semantic validation. */
class NEOGRAPH_PROGRAM_API ProgramSynthesisValidationError final
    : public std::runtime_error {
public:
    ProgramSynthesisValidationError(ProgramSynthesisValidationReceipt receipt, json evidence);

    const ProgramSynthesisValidationReceipt& receipt() const noexcept;
    const json& evidence() const noexcept;

private:
    ProgramSynthesisValidationReceipt receipt_;
    json evidence_;
};

class NEOGRAPH_PROGRAM_API ProgramSynthesisReceipt final {
public:
    static constexpr std::uint32_t STORAGE_SCHEMA_VERSION = 1;
    static ProgramSynthesisReceipt create(ProgramSynthesisReceiptData data);
    static ProgramSynthesisReceipt parse(std::string_view stored_bytes);

    const ProgramSynthesisReceiptData& data() const noexcept;
    const std::string& id() const noexcept;
    std::string serialize_canonical() const;

private:
    struct Impl;
    explicit ProgramSynthesisReceipt(std::shared_ptr<const Impl> impl);
    std::shared_ptr<const Impl> impl_;
};

using ProgramSynthesisReservationResolver =
    std::function<ProgramSynthesisReservation(const ProgramSynthesisProposal&)>;
using ProgramSynthesisAdmissionResolver =
    std::function<ProgramAdmission(const ProgramSynthesisProposal&,
                                   const ProgramBundle&,
                                   const ProgramSynthesisReservation&)>;
using ProgramSynthesisSemanticValidator =
    std::function<ProgramSynthesisSemanticDecision(const ProgramSynthesisProposal&,
                                                   const ProgramBundle&,
                                                   const ProgramSynthesisReservation&)>;
/**
 * Asynchronous semantic validator for host-pumped or coroutine callers (#638).
 * Awaited by continue_child_async when set; synchronous synthesize/synthesize_child
 * entry points require validate_semantics and refuse when only this form is set.
 */
using ProgramSynthesisAsyncSemanticValidator =
    std::function<asio::awaitable<ProgramSynthesisSemanticDecision>(
        const ProgramSynthesisProposal&,
        const ProgramBundle&,
        const ProgramSynthesisReservation&)>;

class ProgramChildSynthesisAuthorization;
/** Atomically debit against authorization.data().source_lineage_head_id, or fail. */
using ProgramChildSynthesisReservationResolver = std::function<ProgramSynthesisReservation(
    const ProgramSynthesisProposal&, const ProgramChildSynthesisAuthorization&)>;

struct ProgramSynthesisGatewayConfig {
    std::shared_ptr<ProgramCompiler> compiler;
    std::shared_ptr<ProgramCatalog> catalog;
    ProgramSynthesisReservationResolver reserve;
    ProgramSynthesisAdmissionResolver admission;
    std::size_t max_source_bytes = 1024 * 1024;
    /**
     * Mandatory host-owned gate between compilation and Catalog admission.
     * At least one of validate_semantics or validate_semantics_async must be set.
     */
    ProgramSynthesisSemanticValidator validate_semantics;
    std::size_t max_semantic_evidence_bytes = 1024 * 1024;
    /** Required by synthesize_child; never falls back to the successor resolver. */
    ProgramChildSynthesisReservationResolver reserve_child;
    /**
     * Asynchronous host-owned semantic validator (#638). When set, continue_child_async
     * awaits it instead of calling validate_semantics. Synchronous synthesize and
     * synthesize_child require validate_semantics and refuse when only this is set.
     */
    ProgramSynthesisAsyncSemanticValidator validate_semantics_async;
};

struct ProgramSynthesisResult {
    ProgramSynthesisReservation reservation;
    ProgramBundle bundle;
    ProgramSynthesisValidationReceipt validation;
    json validation_evidence;
    ProgramVersion version;
    ProgramSynthesisReceipt receipt;
};

/** Identity of the complete sealed source, including imports and module bytes. */
NEOGRAPH_PROGRAM_API std::string program_synthesis_source_identity(const ProgramSource& source);

/** Host-authored grant for one reviewed template instantiation and parent head. */
struct ProgramChildSynthesisGrantData {
    std::string              owner_scope;
    std::string              parent_run_id;
    std::string              parent_program_version_id;
    std::string              parent_policy_fingerprint;
    std::string              lineage_id;
    std::string              expected_lineage_head_id;
    std::string              template_identity;
    std::string              reviewed_source_identity;
    std::string              semantic_validator_identity;
    std::string              semantic_contract_identity;
    std::vector<std::string> allowed_capabilities;
    std::vector<std::string> allowed_effects;
    RunBudget                child_budget_ceiling;
    ExecutionGuarantee       minimum_execution_guarantee = ExecutionGuarantee::Strict;
    /// Counts the complete canonical source envelope, including sealed modules.
    std::size_t max_source_bytes   = 1024 * 1024;
    std::size_t max_sealed_modules = 16;
};

/**
 * Immutable host policy. Parsing verifies integrity, not the issuer's authority.
 * A host must obtain this value from its own reviewed policy/template registry;
 * accepting a grant supplied by the requesting Program is not authorization.
 */
class NEOGRAPH_PROGRAM_API ProgramChildSynthesisGrant final {
public:
    static constexpr std::uint32_t        STORAGE_SCHEMA_VERSION = 1;
    static ProgramChildSynthesisGrant     create(ProgramChildSynthesisGrantData data);
    static ProgramChildSynthesisGrant     parse(std::string_view stored_bytes);
    const ProgramChildSynthesisGrantData& data() const noexcept;
    const std::string&                    id() const noexcept;
    std::string                           serialize_canonical() const;

private:
    friend class detail::SynthesisAccess;
    /// Reads the stored grant body of @p value.
    static ProgramChildSynthesisGrant parse_json(const json& value);

    struct Impl;
    explicit ProgramChildSynthesisGrant(std::shared_ptr<const Impl> impl);
    std::shared_ptr<const Impl> impl_;
};

/** Host-loaded snapshots; no identity or budget is taken from Program input. */
struct ProgramChildSynthesisParent {
    ProgramVersion       version;
    ProgramRunRecord     run;
    ProgramRunLineage    lineage;
    ProgramRunGeneration generation;
    /**
     * What the parent's children already hold for good: the aggregate of its relation head, read with the other
     * snapshots. The lineage keeps a carried copy that may lag behind it, so the budget check uses this value. An empty
     * budget means the parent has no children.
     */
    RunBudget            committed_descendants;
};

struct ProgramChildSynthesisAuthorizationData {
    std::string        proposal_id;
    std::string        grant_id;
    std::string        parent_run_record_id;
    std::string        parent_generation_id;
    std::string        registry_fingerprint;
    std::string        semantic_validator_identity;
    std::string        semantic_contract_identity;
    std::string        lineage_id;
    std::string        source_lineage_head_id;
    RunBudget          parent_remaining;
    RunBudget          child_budget;
    ExecutionGuarantee minimum_execution_guarantee = ExecutionGuarantee::Strict;
};

class NEOGRAPH_PROGRAM_API ProgramChildSynthesisAuthorization;

/** Pure, fail-closed validation before reservation, compilation, or admission. */
NEOGRAPH_PROGRAM_API ProgramChildSynthesisAuthorization
authorize_program_child_synthesis(const ProgramSynthesisProposal&    proposal,
                                  const ProgramChildSynthesisGrant&  grant,
                                  const ProgramChildSynthesisParent& parent);

/**
 * Read-only preflight evidence, not a compile debit, child binding, or spawn
 * permission. The reservation callback must CAS the exact source lineage head;
 * child admission still uses the ordinary runtime budget/lineage boundary.
 */
class NEOGRAPH_PROGRAM_API ProgramChildSynthesisAuthorization final {
public:
    static constexpr std::uint32_t                STORAGE_SCHEMA_VERSION = 1;
    const ProgramChildSynthesisAuthorizationData& data() const noexcept;
    const std::string&                            id() const noexcept;
    std::string                                   serialize_canonical() const;

private:
    struct Impl;
    explicit ProgramChildSynthesisAuthorization(std::shared_ptr<const Impl> impl);
    std::shared_ptr<const Impl> impl_;
    friend NEOGRAPH_PROGRAM_API ProgramChildSynthesisAuthorization authorize_program_child_synthesis(
        const ProgramSynthesisProposal&,
        const ProgramChildSynthesisGrant&,
        const ProgramChildSynthesisParent&);
};

NEOGRAPH_PROGRAM_API void validate_program_child_synthesis_reservation(
    const ProgramChildSynthesisAuthorization& authorization,
    const ProgramSynthesisReservation&        reservation);

struct ProgramChildSynthesisResult {
    ProgramChildSynthesisAuthorization authorization;
    ProgramSynthesisResult             synthesis;
};

class NEOGRAPH_PROGRAM_API ProgramChildSynthesisError final : public std::runtime_error {
public:
    ProgramChildSynthesisError(std::string code, std::string message);
    const std::string& code() const noexcept;

private:
    std::string code_;
};

class ProgramChildSynthesisRecord;

/** Enforces reserve -> compile -> semantic validate -> admit. */
class NEOGRAPH_PROGRAM_API ProgramSynthesisGateway final {
public:
    explicit ProgramSynthesisGateway(ProgramSynthesisGatewayConfig config);
    /** Continue a durably reserved request; publish must CAS each stage before returning. */
    ProgramChildSynthesisRecord continue_child(
        ProgramChildSynthesisRecord                                    record,
        const std::function<void(const ProgramChildSynthesisRecord&)>& publish) const;
    /**
     * The same stages for a caller that cannot block (#557): `publish` is awaited, and so is the catalog's admission, so a
     * store that completes only in a later turn of a host's event loop works. `publish` is taken by value.
     */
    asio::awaitable<ProgramChildSynthesisRecord> continue_child_async(
        ProgramChildSynthesisRecord                                                   record,
        std::function<asio::awaitable<void>(const ProgramChildSynthesisRecord&)>     publish) const;
    ProgramSynthesisResult synthesize(const ProgramSynthesisProposal& proposal) const;
    /** Checked child path; never treats a proposal or returned receipt as authority. */
    ProgramChildSynthesisResult synthesize_child(const ProgramSynthesisProposal&    proposal,
                                                 const ProgramChildSynthesisGrant&  grant,
                                                 const ProgramChildSynthesisParent& parent) const;

private:
    ProgramSynthesisResult synthesize_impl(
        const ProgramSynthesisProposal&           proposal,
        const ProgramChildSynthesisAuthorization* child_authorization) const;
    ProgramSynthesisGatewayConfig config_;
};

}  // namespace neograph::program
