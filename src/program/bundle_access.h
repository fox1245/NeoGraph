#pragma once

#include <neograph/program/bundle.h>

#include <string_view>
#include <vector>

namespace neograph::program::detail {

class ProgramBundleAccess {
public:
    /** A compiled bundle that also keeps the diagnostics the compiler returned. */
    static ProgramBundle compiled(ProgramBundleData data, std::vector<Diagnostic> compile_diagnostics);
    static ProgramBundle parse_json(const json& value);
    static std::string_view canonical_bytes(const ProgramBundle& value) noexcept;
    static const ContractRecord& input_contract_ref(const ProgramBundle& value) noexcept;
    static const ContractRecord& output_contract_ref(const ProgramBundle& value) noexcept;
    static std::string           contract_record_fingerprint(const ContractRecord& contract);
    static void                  validate_admitted_contract_value(
        const json&           value,
        const ContractRecord& contract,
        std::string_view      subject = "Program contract value",
        std::string_view      path    = "$");
};

}  // namespace neograph::program::detail
