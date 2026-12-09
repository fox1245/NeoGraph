// Compile-only source of the NegativeCompile checks (tests/CMakeLists.txt); it is never linked or run.
//
// PgParam is constructed exclusively through its named factories (null, text, binary) and refuses rvalue
// std::string temporaries whose buffer would dangle before libpq sends the query. NEOGRAPH_CASE selects one
// forbidden construction form under NEOGRAPH_NEGATIVE (which must not compile) and pairs it with the valid
// named-factory construction without NEOGRAPH_NEGATIVE (which must compile).
#include "postgres_pipeline.h"

#include <array>
#include <string>
#include <string_view>

namespace neograph_negative_compile {

using neograph::program::detail::PgParam;
using neograph::program::detail::PgWireFormat;

#ifdef NEOGRAPH_NEGATIVE
#if NEOGRAPH_CASE == 1
std::array<PgParam, 1> aggregate_init_without_null_flag() {
    return std::array<PgParam, 1>{PgParam{"a", 1, PgWireFormat::Binary}};
}
#elif NEOGRAPH_CASE == 2
PgParam default_constructed_null_param() {
    return PgParam{};
}
#elif NEOGRAPH_CASE == 3
int temporary_string_in_text_param() {
    auto params = std::array{PgParam::text(std::string(64, 'a'))};
    return static_cast<int>(params.size());
}
#elif NEOGRAPH_CASE == 4
int temporary_string_in_binary_param() {
    auto params = std::array{PgParam::binary(std::string(64, 'a'))};
    return static_cast<int>(params.size());
}
#elif NEOGRAPH_CASE == 5
int dangling_cstr_in_text_param() {
    auto params = std::array{PgParam::text(std::string(64, 'x').c_str())};
    return static_cast<int>(params.size());
}
#elif NEOGRAPH_CASE == 6
int cstr_variable_in_text_param() {
    const char* raw    = "owner-a";
    auto        params = std::array{PgParam::text(raw)};
    return static_cast<int>(params.size());
}
#elif NEOGRAPH_CASE == 7
int cstr_literal_with_zero_byte_in_binary_param() {
    auto params = std::array{PgParam::binary("a\0b")};
    return static_cast<int>(params.size());
}
#elif NEOGRAPH_CASE == 8
int dangling_cstr_in_binary_param() {
    auto params = std::array{PgParam::binary(std::string(64, 'x').c_str())};
    return static_cast<int>(params.size());
}
#elif NEOGRAPH_CASE == 9
int temporary_string_view_in_binary_param() {
    auto params = std::array{PgParam::binary(std::string_view(std::string(64, 'x')))};
    return static_cast<int>(params.size());
}
#elif NEOGRAPH_CASE == 10
int string_view_in_binary_param() {
    std::string      s(64, 'x');
    std::string_view sv(s);
    auto             params = std::array{PgParam::binary(sv)};
    return static_cast<int>(params.size());
}
#elif NEOGRAPH_CASE == 11
int temporary_string_view_in_text_param() {
    auto params = std::array{PgParam::text(std::string_view(std::string(64, 'x')))};
    return static_cast<int>(params.size());
}
#else
#error "NEOGRAPH_CASE must be 1 through 11"
#endif
#else
#if NEOGRAPH_CASE == 1
std::array<PgParam, 1> named_binary_factory() {
    const std::string value("a", 1);
    return std::array<PgParam, 1>{PgParam::binary(value)};
}
#elif NEOGRAPH_CASE == 2
PgParam named_null_factory() {
    return PgParam::null();
}
#elif NEOGRAPH_CASE == 3
int lvalue_string_in_text_param() {
    const std::string value(64, 'a');
    auto              params = std::array{PgParam::text(value)};
    return static_cast<int>(params.size());
}
#elif NEOGRAPH_CASE == 4
int lvalue_string_in_binary_param() {
    const std::string value(64, 'a');
    auto              params = std::array{PgParam::binary(value)};
    return static_cast<int>(params.size());
}
#elif NEOGRAPH_CASE == 5
int owning_string_in_text_param_for_cstr_temp() {
    const std::string value(64, 'x');
    auto              params = std::array{PgParam::text(value)};
    return static_cast<int>(params.size());
}
#elif NEOGRAPH_CASE == 6
int owning_string_in_text_param_for_cstr_var() {
    const std::string value("owner-a");
    auto              params = std::array{PgParam::text(value)};
    return static_cast<int>(params.size());
}
#elif NEOGRAPH_CASE == 7
int owning_string_with_zero_byte_in_binary_param() {
    const std::string value("a\0b", 3);
    auto              params = std::array{PgParam::binary(value)};
    return static_cast<int>(params.size());
}
#elif NEOGRAPH_CASE == 8
int owning_string_in_binary_param_for_cstr_temp() {
    const std::string value(64, 'x');
    auto              params = std::array{PgParam::binary(value)};
    return static_cast<int>(params.size());
}
#elif NEOGRAPH_CASE == 9
int owning_string_in_binary_param_for_temp_view() {
    const std::string value(64, 'x');
    auto              params = std::array{PgParam::binary(value)};
    return static_cast<int>(params.size());
}
#elif NEOGRAPH_CASE == 10
int owning_string_in_binary_param_for_view() {
    const std::string value(64, 'x');
    auto              params = std::array{PgParam::binary(value)};
    return static_cast<int>(params.size());
}
#elif NEOGRAPH_CASE == 11
int owning_string_in_text_param_for_temp_view() {
    const std::string value(64, 'x');
    auto              params = std::array{PgParam::text(value)};
    return static_cast<int>(params.size());
}
#else
#error "NEOGRAPH_CASE must be 1 through 11"
#endif
#endif

}  // namespace neograph_negative_compile
