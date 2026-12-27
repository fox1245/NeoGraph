/**
 * @file program/compiler.h
 * @brief Pure versioned Program source compiler.
 */
#pragma once

#include <neograph/graph/configuration_failure.h>
#include <neograph/program/admission.h>
#include <neograph/program/bundle.h>
#include <neograph/program/module.h>
#include <neograph/program/schema.h>
#include <neograph/program/registry.h>
#include <neograph/program/result.h>
#include <neograph/program/wasm.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace neograph::program {

struct JavaScriptCompileLimits {
    /// The default of `max_stack_bytes`: 512 KiB of the C stack in a native build, and 48 KiB of the
    /// module's own stack in a WebAssembly (Emscripten) build. The host's call stack, which a module
    /// can neither read nor recover from, is used up between 1.5 and 7 times as fast as the
    /// module's, depending on what recurses, so what a module can count safely is a small share of
    /// what a native thread has (wasm/README.md has the measurements).
#if defined(__EMSCRIPTEN__)
    static constexpr std::size_t kDefaultStackBytes = 48u * 1024u;
#else
    static constexpr std::size_t kDefaultStackBytes = 512u * 1024u;
#endif

    /// The smallest `max_stack_bytes`, and the smallest RuntimeConfig::javascript_stack_bytes, that is
    /// accepted: a smaller value is nearly always a count of KiB given as bytes. It is a floor against
    /// that mistake, not a promise that a source runs in so little: a build may need more to start
    /// the engine (a sanitizer build needs about 10 KiB), and a source that cannot start fails with a
    /// diagnostic whose witness reports the stack.
    static constexpr std::size_t kMinStackBytes = 4u * 1024u;

    std::size_t   memory_limit_bytes          = 32u * 1024u * 1024u;
    /// Stack bytes the control runtime may use. A WebAssembly (Emscripten) build counts the
    /// module's own stack in linear memory and honours this as far as that stack holds
    /// (javascript_stack_ceiling()); a value that the host's call stack cannot carry ends in a trap
    /// that the module cannot recover from (deps/quickjs/NEOGRAPH_PROVENANCE). The `max_stack_bytes`
    /// of a limit diagnostic's witness reports the value in force.
    std::size_t   max_stack_bytes             = kDefaultStackBytes;
    std::uint64_t max_interrupt_polls         = 1'000'000u;
    std::uint64_t max_wall_time_ms            = 60'000u;
    std::size_t   max_generated_document_bytes = 16u * 1024u * 1024u;
};

#if defined(__EMSCRIPTEN__)
/**
 * WebAssembly only: the size of the module's own stack less 64 KiB. That is the engine's own reserve
 * (16 KiB) and room for the frames that are already on the stack when the engine starts, so a
 * `max_stack_bytes` up to it is honoured in full while those frames take less than 48 KiB, and a
 * larger one is cut to what the stack holds at the time. The `max_stack_bytes` in the witness of a
 * limit diagnostic is the size in force.
 */
NEOGRAPH_PROGRAM_API std::size_t javascript_stack_ceiling() noexcept;
#endif

/**
 * Host-owned admissible runtime budget interval for a JavaScript Program.
 *
 * The interval is sealed into the resulting immutable bundle. It is useful
 * for a successor that will inherit a debited lineage remainder: the maximum
 * remains an authority ceiling while the minimum expresses only the runtime
 * structural floor that must still be available at activation.
 */
struct ProgramBudgetBounds {
    RunBudget minimum;
    RunBudget maximum;

    bool operator==(const ProgramBudgetBounds&) const = default;
};

struct ProgramCompilerConfig {
    // Exact opaque build identity. It identifies Program normalization,
    // closure, Core-parser, round-trip, and validator semantics together.
    // Mandatory, nonempty UTF-8; do not synthesize from pointer/RTTI/process state.
    std::string compiler_build_id;
    // Applied only to SourceKind::JavaScript. Limits are host policy, not
    // source-authored semantics; changing them requires a new build identity.
    JavaScriptCompileLimits javascript;
    // Resource ceilings applied to core.wasm_node and core.wasm_condition artifacts.
    WasmResourceLimits      wasm;
    // Host-import call ceilings applied to WASM nodes/conditions using neograph_host imports.
    WasmHostCallLimits      wasm_host;
    /**
     * Exact JavaScript frontend identity. These defaults describe the
     * vendored QuickJS target; changing any value is a semantic compiler
     * change and therefore changes every JavaScript bundle identity.
     */
    std::string quickjs_release = std::string(ProgramSource::JAVASCRIPT_ENGINE_VERSION);
    std::string quickjs_archive_digest =
        std::string(ProgramSource::JAVASCRIPT_QUICKJS_ARCHIVE_DIGEST);
    std::string quickjs_build_options =
        std::string(ProgramSource::JAVASCRIPT_QUICKJS_BUILD_OPTIONS);
    std::string javascript_profile = std::string(ProgramSource::JAVASCRIPT_PROFILE);
    std::uint32_t javascript_profile_version = ProgramSource::JAVASCRIPT_PROFILE_VERSION;
    std::uint32_t ng_api_version            = ProgramSource::JAVASCRIPT_NG_API_VERSION;
    /**
     * Reject any cycle in the routed Core graph (P_CORE_E16), for hosts that
     * need a DAG such as plans and checklists. Loops are valid otherwise; an
     * accepted program compiles to the same bundle either way.
     */
    bool require_acyclic = false;
    /**
     * Return the routed successor table of the root Core (X2) as a
     * P_CORE_ROUTES note in the returned diagnostics, for tools and models
     * that need to see how the scheduler will route. Never sealed: the bundle
     * is the same either way.
     */
    bool echo_routes = false;
    /**
     * Run the opt-in soundness check (X3) on the root Core and return its
     * findings as P_CORE_S1-P_CORE_S5 warnings with witness traces, plus a
     * P_CORE_SOUNDNESS summary: a note when every run was explored, a warning
     * when runs after a node declaring Command.goto or Send were not
     * analyzable or the state cap was reached. Never sealed: the bundle is the
     * same either way.
     */
    bool soundness_check = false;
    /// States the soundness check visits at most before it reports "not checked".
    std::size_t soundness_state_cap = 100000;
    /**
     * Maximum supported child Program hierarchy depth; defaults to
     * MAX_SUPPORTED_CHILD_DEPTH (8). The compiler and the admission policy each
     * enforce their own ceiling, so the effective ceiling is the smaller of the
     * two: a disagreement only refuses more, never admits more.
     */
    std::uint32_t max_supported_child_depth = MAX_SUPPORTED_CHILD_DEPTH;
};

/// Also a graph::ConfigurationFailure (#364): inside a Core node it is
/// NG.ConfigError, never retried and never routed.
class NEOGRAPH_PROGRAM_API ProgramCompileError final : public std::runtime_error,
                                          public graph::ConfigurationFailure {
public:
    explicit ProgramCompileError(std::vector<Diagnostic> diagnostics);
    const std::vector<Diagnostic>& diagnostics() const noexcept;

private:
    std::vector<Diagnostic> diagnostics_;
};

class NEOGRAPH_PROGRAM_API ProgramCompiler {
public:
    /** Legacy v1 source identifier retained for source compatibility. */
    static constexpr std::uint32_t PROGRAM_SCHEMA_VERSION =
        neograph::program::PROGRAM_SCHEMA_VERSION_V1;

    ProgramCompiler(RegistrySnapshot registry, ProgramCompilerConfig config);
    ProgramCompiler(ProgramCompiler&&) noexcept;
    ProgramCompiler& operator=(ProgramCompiler&&) noexcept;
    ProgramCompiler(const ProgramCompiler&)            = delete;
    ProgramCompiler& operator=(const ProgramCompiler&) = delete;
    ~ProgramCompiler();

    const std::string& compiler_build_id() const noexcept;
    const std::string& registry_snapshot_fingerprint() const noexcept;
    ProgramBundle      compile(const ProgramSource& source) const;
    /**
     * Compile JavaScript with a host-owned declared budget. The source
     * envelope remains unchanged; this only replaces the evaluator's
     * conservative generic budget before admission.
     */
    ProgramBundle compile(const ProgramSource& source, const RunBudget& javascript_budget) const;
    /**
     * Compile JavaScript with host-owned admissible budget bounds. The
     * compiler rejects inverted bounds before evaluating the Program source.
     */
    ProgramBundle compile(const ProgramSource& source,
                          const ProgramBudgetBounds& javascript_budget_bounds) const;
    /**
     * Compile JavaScript under one exact host-owned runtime budget and
     * invocation/result contract pair. Host values replace source-authored
     * declarations before parsing and admission.
     */
    ProgramBundle compile(const ProgramSource&  source,
                          const RunBudget&      javascript_budget,
                          const ContractRecord& input_contract,
                          const ContractRecord& output_contract) const;
    /** Compile only when the source imports exactly one verified module closure. */
    ProgramBundle compile(const ProgramSource& source, const ModuleResolution& resolution) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace neograph::program
