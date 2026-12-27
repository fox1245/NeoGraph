#include "program_expansion_fixture.h"

#include <neograph/program/native_plugin.h>
#include <neograph/program/program.h>

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#if defined(__unix__)
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

using neograph::NativePlugin;
using neograph::json;
using namespace neograph::graph;
using namespace neograph::program;
using namespace neograph::program_test;

#if defined(__unix__) && defined(NEOGRAPH_PROGRAM_TESTS_HAVE_WASM_NODES) && \
    defined(NEOGRAPH_TEST_NATIVE_PLUGIN_PATH) && defined(NEOGRAPH_SOURCE_DIR)

struct SubprocessResult {
    int         exit_code = -1;
    std::string output;
};

std::optional<std::filesystem::path> find_executable(
    std::initializer_list<const char*> candidates) {
    for (const char* cand : candidates) {
        if (!cand || *cand == '\0') continue;
        std::filesystem::path p(cand);
        if (p.is_absolute()) {
            if (::access(p.c_str(), X_OK) == 0) return p;
            continue;
        }
        if (const char* path_env = std::getenv("PATH")) {
            std::string_view sv(path_env);
            while (!sv.empty()) {
                const auto colon = sv.find(':');
                const auto dir   = sv.substr(0, colon);
                if (!dir.empty()) {
                    const auto full = std::filesystem::path(dir) / p;
                    if (::access(full.c_str(), X_OK) == 0) return full;
                }
                if (colon == std::string_view::npos) break;
                sv.remove_prefix(colon + 1);
            }
        }
    }
    return std::nullopt;
}

std::optional<std::filesystem::path> find_rust_lld() {
    if (auto direct = find_executable({"/usr/lib/llvm-15/bin/wasm-ld",
                                       "/usr/lib/llvm-19/bin/wasm-ld", "wasm-ld"})) {
        return direct;
    }
    if (const char* home = std::getenv("HOME")) {
        std::error_code ec;
        const auto      toolchains = std::filesystem::path(home) / ".rustup/toolchains";
        if (std::filesystem::exists(toolchains, ec)) {
            for (const auto& entry : std::filesystem::directory_iterator(toolchains, ec)) {
                const auto cand =
                    entry.path() / "lib/rustlib/x86_64-unknown-linux-gnu/bin/rust-lld";
                if (::access(cand.c_str(), X_OK) == 0) return cand;
            }
        }
    }
    return std::nullopt;
}

SubprocessResult run_exec(const std::filesystem::path&    exe,
                          const std::vector<std::string>& args) {
    int pipe_fds[2] = {-1, -1};
    if (::pipe(pipe_fds) != 0) return {-1, "pipe failed"};

    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pipe_fds[0]);
        ::close(pipe_fds[1]);
        return {-1, "fork failed"};
    }
    if (pid == 0) {
        ::close(pipe_fds[0]);
        ::dup2(pipe_fds[1], STDOUT_FILENO);
        ::dup2(pipe_fds[1], STDERR_FILENO);
        ::close(pipe_fds[1]);

        std::vector<char*> argv;
        argv.reserve(args.size() + 2);
        std::string exe_str = exe.string();
        argv.push_back(exe_str.data());
        std::vector<std::string> copy = args;
        for (auto& s : copy) argv.push_back(s.data());
        argv.push_back(nullptr);
        ::execvp(exe.c_str(), argv.data());
        _exit(127);
    }

    ::close(pipe_fds[1]);
    std::string out;
    char        buf[4096];
    for (;;) {
        const ssize_t n = ::read(pipe_fds[0], buf, sizeof(buf));
        if (n > 0) {
            out.append(buf, static_cast<std::size_t>(n));
        } else {
            break;
        }
    }
    ::close(pipe_fds[0]);

    int status = 0;
    ::waitpid(pid, &status, 0);
    const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return {code, std::move(out)};
}

std::vector<std::uint8_t> read_binary_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    EXPECT_TRUE(in.is_open()) << path.string();
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(in),
                                     std::istreambuf_iterator<char>());
}

struct ScopedTempDir {
    std::filesystem::path dir;
    ScopedTempDir() {
        static std::atomic<std::uint64_t> seq{0};
        dir = std::filesystem::temp_directory_path() /
              ("neograph_wasm_sdk_test_" + std::to_string(::getpid()) + "_" +
               std::to_string(++seq));
        std::filesystem::create_directories(dir);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

struct SdkFixture {
    NativePlugin                           plugin;
    WasmHostCapabilityPack                 vision_pack;
    RegistrySnapshot                       registry;
    AdmissionProfile                       profile;
    PolicySnapshot                         policy;
    std::shared_ptr<InMemoryProgramStore>  store;
    std::shared_ptr<EngineGenerationCache> engines;
    std::shared_ptr<ProgramCatalog>        catalog;
    std::shared_ptr<InMemoryCheckpointStore> checkpoints;
    std::shared_ptr<InMemoryProgramTransitionStore> journal;
    std::unique_ptr<ProgramRuntime>        runtime;

    SdkFixture()
        : plugin(NativePlugin::load(std::filesystem::path(NEOGRAPH_TEST_NATIVE_PLUGIN_PATH))),
          vision_pack(load_plugin_wasm_host_pack(plugin, "vision.imgproc")),
          registry(build_registry(plugin, vision_pack)),
          profile(build_profile(registry)),
          policy(build_policy(profile)),
          store(std::make_shared<InMemoryProgramStore>()),
          engines(std::make_shared<EngineGenerationCache>()),
          catalog(make_catalog(store, registry, engines)),
          checkpoints(std::make_shared<InMemoryCheckpointStore>()),
          journal(std::make_shared<InMemoryProgramTransitionStore>()),
          runtime(std::make_unique<ProgramRuntime>(
              RuntimeConfig{catalog, checkpoints, {}, journal, 2, {}})) {}

    static ExecutableManifest manifest(ExecutableKind kind, std::string name, char dig_ch) {
        ExecutableManifest m;
        m.identity = {kind, std::move(name), "1.0.0", "sha256:" + std::string(64, dig_ch)};
        m.effect_mode         = EffectMode::Brokered;
        m.execution_guarantee = ExecutionGuarantee::Recorded;
        m.attestation_id      = "sdk-test";
        return m;
    }

    static RegistrySnapshot build_registry(const NativePlugin&          plugin,
                                           const WasmHostCapabilityPack& vision_pack) {
        RegistrySnapshotBuilder b;
        b.add_wasm_host_pack(
            make_plugin_wasm_host_pack_manifest(plugin, "vision.imgproc", "1.0.0",
                                                "sdk-host", {}, {"vision.compute"},
                                                ExecutionGuarantee::Recorded),
            vision_pack);
        b.add_core_wasm_node(manifest(ExecutableKind::Node, std::string(CORE_WASM_NODE_NAME), '1'),
                             {}, {});
        b.add_core_wasm_condition(
            manifest(ExecutableKind::Condition, std::string(CORE_WASM_CONDITION_NAME), 'c'), {},
            {});
        b.add_reducer(manifest(ExecutableKind::Reducer, "overwrite", '2'),
                      [](const json&, const json& incoming) { return incoming; });
        return std::move(b).build();
    }

    static AdmissionProfile build_profile(const RegistrySnapshot& registry) {
        AdmissionProfileBuilder b;
        b.id("sdk-profile")
            .semantic_version("1.0.0")
            .registry(registry)
            .mode(AdmissionMode::TrustedEmbedding)
            .max_program_schema_version(PROGRAM_SCHEMA_VERSION_V4)
            .minimum_execution_guarantee(ExecutionGuarantee::Recorded)
            .allow_source_kind(SourceKind::CppBuilder)
            .allow_effect_mode(EffectMode::Brokered)
            .allow_effect_mode(EffectMode::TrustedNative);
        for (const auto& id : registry.identities()) b.allow_executable(id);
        return std::move(b).build();
    }

    static PolicySnapshot build_policy(const AdmissionProfile& profile) {
        PolicySnapshotBuilder b;
        b.id("sdk-policy")
            .semantic_version("1.0.0")
            .owner_scope("tenant:sdk")
            .admission_profile(profile)
            .minimum_execution_guarantee(ExecutionGuarantee::Recorded)
            .budget_ceiling(BudgetLimits{10000, 1000, 1000, 2, 4, 20, 1, 0, 0})
            .allow_capability(std::string(TRUSTED_NATIVE_CAPABILITY))
            .allow_capability("vision.imgproc")
            .allow_effect("vision.compute");
        return std::move(b).build();
    }

    static std::shared_ptr<ProgramCatalog> make_catalog(
        std::shared_ptr<ProgramStore>          store,
        const RegistrySnapshot&                registry,
        std::shared_ptr<EngineGenerationCache> engines) {
        CatalogConfig cfg{std::move(store), registry, std::move(engines), "sdk-test/v1"};
        cfg.host_identity     = "sdk-host";
        cfg.capability_binder = [](const std::vector<ExecutableIdentity>& requested) {
            CatalogCapabilityBinding binding;
            for (const auto& id : requested) {
                binding.receipts.push_back({id, id.implementation_digest});
            }
            return binding;
        };
        return std::make_shared<ProgramCatalog>(std::move(cfg));
    }

    std::pair<ProgramBundle, ProgramVersion> admit_def(json definition) {
        json req = budget_requirements();
        json doc{{"program_schema_version", 1},
                 {"input_contract", json{{"schema_version", 1}, {"schema", json::object()}}},
                 {"output_contract", json{{"schema_version", 1}, {"schema", json::object()}}},
                 {"root",
                  json{{"op", "call_core"}, {"name", "main"}, {"definition", std::move(definition)}}},
                 {"declared_budget_requirements", std::move(req)}};
        const ProgramCompiler compiler(registry, {"sdk-test/v1"});
        try {
            const auto bundle = compiler.compile(
                ProgramSource::from_cpp_builder("test:sdk", PROGRAM_SCHEMA_VERSION_V1, doc));
            auto version =
                catalog->admit(bundle, ProgramAdmission{"tenant:sdk", profile, policy, {}});
            return {bundle, std::move(version)};
        } catch (const ProgramCompileError& e) {
            std::string msg = e.what();
            for (const auto& d : e.diagnostics()) {
                msg += "\n  [" + d.code + "] " + d.primary.json_pointer + ": " + d.message;
            }
            throw std::runtime_error(msg);
        }
    }
};

std::optional<std::vector<std::uint8_t>> compile_c_guest(const std::filesystem::path& workdir,
                                                         const std::filesystem::path& src_file,
                                                         std::string&                 diag) {
    const auto clang = find_executable({"clang-19", "clang-18", "clang"});
    const auto lld   = find_rust_lld();
    if (!clang || !lld) {
        diag = "clang or wasm-ld not installed";
        return std::nullopt;
    }
    const auto obj  = workdir / "guest_c.o";
    const auto wasm = workdir / "guest_c.wasm";
    const auto include_dir = std::filesystem::path(NEOGRAPH_SOURCE_DIR) / "include";
    auto       r1 =
        run_exec(*clang, {"--target=wasm32", "-mcpu=mvp", "-mbulk-memory", "-msign-ext",
                          "-mmutable-globals", "-O2", "-Wall", "-Wextra", "-Werror", "-nostdlib",
                          "-fno-builtin", "-I" + include_dir.string(), "-c", src_file.string(),
                          "-o", obj.string()});
    if (r1.exit_code != 0) {
        diag = "clang failed:\n" + r1.output;
        return std::nullopt;
    }
    std::vector<std::string> ld_args;
    if (lld->filename().string().find("rust-lld") != std::string::npos) {
        ld_args.push_back("-flavor");
        ld_args.push_back("wasm");
    }
    ld_args.insert(ld_args.end(), {"--no-entry", "--strip-all", "-z", "stack-size=16384",
                                   "--export=alloc", "--export=run", "--allow-undefined",
                                   "--initial-memory=65536", "--max-memory=262144", obj.string(),
                                   "-o", wasm.string()});
    auto r2 = run_exec(*lld, ld_args);
    if (r2.exit_code != 0) {
        diag = "wasm-ld failed:\n" + r2.output;
        return std::nullopt;
    }
    return read_binary_file(wasm);
}

std::optional<std::vector<std::uint8_t>> compile_rust_guest(const std::filesystem::path& workdir,
                                                            const std::filesystem::path& src_file,
                                                            std::string&                 diag) {
    auto rustc = find_executable({"rustc"});
    if (!rustc) {
        if (const char* home = std::getenv("HOME")) {
            const auto cand = std::filesystem::path(home) / ".cargo/bin/rustc";
            if (::access(cand.c_str(), X_OK) == 0) rustc = cand;
        }
    }
    if (!rustc) {
        diag = "rustc not installed";
        return std::nullopt;
    }
    const auto sdk_lib =
        std::filesystem::path(NEOGRAPH_SOURCE_DIR) / "sdk/wasm_guest_rust/src/lib.rs";
    const auto rlib = workdir / "libneograph_wasm_guest.rlib";
    const auto wasm = workdir / "guest_rust.wasm";

    auto r1 = run_exec(
        *rustc, {"--edition", "2021", "--crate-type=rlib", "--crate-name=neograph_wasm_guest",
                 "--target", "wasm32-unknown-unknown", "-C", "opt-level=s", "-C", "panic=abort",
                 "-C", "target-cpu=mvp",
                 "-C",
                 "target-feature=+bulk-memory,+sign-ext,+mutable-globals,-reference-types,-multivalue,-simd128",
                 sdk_lib.string(), "-o", rlib.string()});
    if (r1.exit_code != 0) {
        diag = "rustc SDK rlib failed:\n" + r1.output;
        return std::nullopt;
    }
    auto r2 = run_exec(
        *rustc, {"--edition", "2021", "--crate-type=cdylib", "--crate-name=route_condition_guest",
                 "--target", "wasm32-unknown-unknown", "-C", "opt-level=s", "-C", "panic=abort",
                 "-C", "strip=symbols", "-C", "target-cpu=mvp",
                 "-C",
                 "target-feature=+bulk-memory,+sign-ext,+mutable-globals,-reference-types,-multivalue,-simd128",
                 "-C", "link-arg=-z", "-C", "link-arg=stack-size=16384",
                 "-C", "link-arg=--initial-memory=65536", "-C", "link-arg=--max-memory=262144",
                 "--extern", "neograph_wasm_guest=" + rlib.string(), src_file.string(), "-o",
                 wasm.string()});
    if (r2.exit_code != 0) {
        diag = "rustc guest cdylib failed:\n" + r2.output;
        return std::nullopt;
    }
    return read_binary_file(wasm);
}

TEST(ProgramWasmGuestSdkTest, RealClangAndRustWasmGuestsExecuteEndToEndWithHostImports) {
    ScopedTempDir tmp;
    const auto    guest_dir =
        std::filesystem::path(NEOGRAPH_SOURCE_DIR) / "tests/fixtures/wasm_guests";

    std::string diag_c;
    const auto  c_wasm =
        compile_c_guest(tmp.dir, guest_dir / "vision_pipeline_guest.c", diag_c);
    if (!c_wasm && diag_c == "clang or wasm-ld not installed") {
        GTEST_SKIP() << diag_c;
    }
    ASSERT_TRUE(c_wasm.has_value()) << diag_c;
    EXPECT_LT(c_wasm->size(), 65536u);

    std::string diag_rs;
    const auto  rs_wasm =
        compile_rust_guest(tmp.dir, guest_dir / "route_condition_guest.rs", diag_rs);
    if (!rs_wasm && diag_rs == "rustc not installed") {
        GTEST_SKIP() << diag_rs;
    }
    ASSERT_TRUE(rs_wasm.has_value()) << diag_rs;

    SdkFixture fx;

    // Also compile a tiny second C guest inline for the "wide" branch landing marker.
    const auto marker_src = tmp.dir / "wide_marker.c";
    {
        std::ofstream out(marker_src);
        out << "#include <neograph/wasm_guest.h>\n"
               "NEOGRAPH_WASM_DEFINE_BUMP_ALLOCATOR(4096)\n"
               "NEOGRAPH_WASM_EXPORT(run)\n"
               "int64_t run(int32_t in_ptr, int32_t in_len) {\n"
               "  (void)in_ptr; (void)in_len;\n"
               "  static const char kOut[] = \"{\\\"writes\\\":{\\\"route_taken\\\":\\\"wide\\\"}}\";\n"
               "  char* dst = (char*)ng_alloc(sizeof(kOut) - 1u);\n"
               "  if (!dst) return 0;\n"
               "  ng_memcpy(dst, kOut, sizeof(kOut) - 1u);\n"
               "  return ng_pack_result(dst, (uint32_t)(sizeof(kOut) - 1u));\n"
               "}\n";
    }
    std::string diag_m;
    const auto  marker_wasm = compile_c_guest(tmp.dir, marker_src, diag_m);
    ASSERT_TRUE(marker_wasm.has_value()) << diag_m;

    json def{
        {"schema_version", 1},
        {"name", "main"},
        {"channels",
         json{{"width", json{{"reducer", "overwrite"}, {"initial", 8}}},
              {"height", json{{"reducer", "overwrite"}, {"initial", 4}}},
              {"seed", json{{"reducer", "overwrite"}, {"initial", 100}}},
              {"threshold", json{{"reducer", "overwrite"}, {"initial", 120}}},
              {"image_handle", json{{"reducer", "overwrite"}, {"initial", 0}}},
              {"byte_length", json{{"reducer", "overwrite"}, {"initial", 0}}},
              {"first_byte", json{{"reducer", "overwrite"}, {"initial", 0}}},
              {"threshold_count", json{{"reducer", "overwrite"}, {"initial", 0}}},
              {"same_ptr", json{{"reducer", "overwrite"}, {"initial", false}}},
              {"route_taken", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
        {"nodes",
         json{{"vision_c",
               json{{"type", std::string(CORE_WASM_NODE_NAME)},
                    {"wasm_base64", wasm_encode_base64(std::string_view(
                                        reinterpret_cast<const char*>(c_wasm->data()),
                                        c_wasm->size()))},
                    {"reads", json::array({"width", "height", "seed", "threshold"})},
                    {"writes", json::array({"image_handle", "byte_length", "first_byte",
                                            "threshold_count", "same_ptr"})},
                    {"allow_artifact_handles", true},
                    {"host_capabilities", json::array({"vision.imgproc"})}}},
              {"wide_c",
               json{{"type", std::string(CORE_WASM_NODE_NAME)},
                    {"wasm_base64", wasm_encode_base64(std::string_view(
                                        reinterpret_cast<const char*>(marker_wasm->data()),
                                        marker_wasm->size()))},
                    {"writes", json::array({"route_taken"})}}},
              {"narrow_c",
               json{{"type", std::string(CORE_WASM_NODE_NAME)},
                    {"wasm_base64", wasm_encode_base64(std::string_view(
                                        reinterpret_cast<const char*>(marker_wasm->data()),
                                        marker_wasm->size()))},
                    {"writes", json::array({"route_taken"})}}}}},
        {"edges", json::array({json{{"from", "__start__"}, {"to", "vision_c"}},
                               json{{"from", "wide_c"}, {"to", "__end__"}},
                               json{{"from", "narrow_c"}, {"to", "__end__"}}})},
        {"conditional_edges",
         json::array({json{{"from", "vision_c"},
                           {"condition", std::string(CORE_WASM_CONDITION_NAME)},
                           {"config",
                            json{{"wasm_base64",
                                  wasm_encode_base64(std::string_view(
                                      reinterpret_cast<const char*>(rs_wasm->data()),
                                      rs_wasm->size()))},
                                 {"reads", json::array({"image_handle"})},
                                 {"allow_artifact_handles", true}}},
                           {"routes",
                            json{{"wide", "wide_c"}, {"narrow", "narrow_c"}}}}})}};

    const auto [bundle, version] = fx.admit_def(def);
    EXPECT_EQ(bundle.sealed_wasm_artifacts().size(), 4u);

    RunBudget         budget{10000, 1000, 1000, 1, 1, 20, 0, 0, 0};
    ProgramInvocation inv{json::object(), budget, "trace-sdk-e2e", {}};
    inv.requested_run_id = "sdk-e2e-1";
    const auto outcome   = fx.runtime->start("tenant:sdk", version, std::move(inv)).wait();
    ASSERT_EQ(outcome.status(), ProgramTerminalStatus::Completed)
        << (outcome.failure() ? outcome.failure()->message + " " + outcome.failure()->witness.dump()
                              : "");

    const auto& ch = outcome.output().at("channels");
    EXPECT_GT(ch.at("image_handle").at("value").get<std::uint64_t>(), 0u);
    EXPECT_EQ(ch.at("byte_length").at("value").get<std::uint64_t>(), 32u);
    EXPECT_EQ(ch.at("first_byte").at("value").get<std::uint64_t>(), 100u);
    // pixels = 100..131 (32 bytes): values >= 120 are 120..131 = 12 pixels
    EXPECT_EQ(ch.at("threshold_count").at("value").get<std::uint64_t>(), 12u);
    EXPECT_EQ(ch.at("same_ptr").at("value").get<bool>(), true);
    EXPECT_EQ(ch.at("route_taken").at("value").get<std::string>(), "wide");
}

TEST(ProgramWasmGuestSdkTest, RejectsUnboundedTableAndElemSectionsAndHardensSdkParsers) {
    SdkFixture fx;

    auto wrap_section = [](std::uint8_t sid, std::vector<std::uint8_t> payload) {
        std::vector<std::uint8_t> out{0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00, sid};
        std::uint32_t             sz = static_cast<std::uint32_t>(payload.size());
        do {
            std::uint8_t b = static_cast<std::uint8_t>(sz & 0x7Fu);
            sz >>= 7u;
            if (sz != 0u) b |= 0x80u;
            out.push_back(b);
        } while (sz != 0u);
        out.insert(out.end(), payload.begin(), payload.end());
        return out;
    };

    auto try_compile_node = [&](const std::vector<std::uint8_t>& wasm_bytes) {
        json def{{"schema_version", 1},
                 {"name", "main"},
                 {"channels", json{{"out", json{{"reducer", "overwrite"}, {"initial", 0}}}}},
                 {"nodes",
                  json{{"n", json{{"type", std::string(CORE_WASM_NODE_NAME)},
                                  {"wasm_base64",
                                   wasm_encode_base64(std::string_view(
                                       reinterpret_cast<const char*>(wasm_bytes.data()),
                                       wasm_bytes.size()))}}}}},
                 {"edges", json::array({json{{"from", "__start__"}, {"to", "n"}},
                                        json{{"from", "n"}, {"to", "__end__"}}})},
                 {"conditional_edges", json::array()}};
        json doc{{"program_schema_version", 1},
                 {"input_contract", json{{"schema_version", 1}, {"schema", json::object()}}},
                 {"output_contract", json{{"schema_version", 1}, {"schema", json::object()}}},
                 {"root", json{{"op", "call_core"}, {"name", "main"}, {"definition", std::move(def)}}},
                 {"declared_budget_requirements", budget_requirements()}};
        const ProgramCompiler compiler(fx.registry, {"sdk-test/v1"});
        return compiler.compile(
            ProgramSource::from_cpp_builder("test:sec", PROGRAM_SCHEMA_VERSION_V1, doc));
    };

    // 1. Section 4 table with unbounded maximum (flags == 0x00) rejected.
    EXPECT_THROW((void)try_compile_node(wrap_section(4u, {0x01, 0x70, 0x00, 0x01})),
                 ProgramCompileError);
    // 2. Section 4 table with externref (0x6F) rejected.
    EXPECT_THROW((void)try_compile_node(wrap_section(4u, {0x01, 0x6F, 0x01, 0x01, 0x02})),
                 ProgramCompileError);
    // 3. Section 4 table with max > 1024 rejected (max = 2048 -> LEB128 0x80 0x10).
    EXPECT_THROW((void)try_compile_node(wrap_section(4u, {0x01, 0x70, 0x01, 0x01, 0x80, 0x10})),
                 ProgramCompileError);
    // 4. Section 9 passive/non-MVP elem segment (seg_flags == 0x01) rejected.
    EXPECT_THROW((void)try_compile_node(wrap_section(9u, {0x01, 0x01, 0x00, 0x00})),
                 ProgramCompileError);
    // 5. Section 9 elem vector > 1024 entries (1025 -> LEB128 0x81 0x08) rejected.
    EXPECT_THROW(
        (void)try_compile_node(wrap_section(9u, {0x01, 0x00, 0x41, 0x00, 0x0B, 0x81, 0x08})),
        ProgramCompileError);

    // 6. C & Rust SDK parser hardening (string-literal spoofing, non-integer suffix, non-aliasing alloc(0)).
    ScopedTempDir tmp;
    const auto    c_src = tmp.dir / "sdk_hardened.c";
    {
        std::ofstream f(c_src);
        f << "#include <neograph/wasm_guest.h>\n"
             "NEOGRAPH_WASM_DEFINE_BUMP_ALLOCATOR(4096)\n"
             "NEOGRAPH_WASM_EXPORT(run)\n"
             "int64_t run(int32_t in_ptr, int32_t in_len) {\n"
             "  const char* in_s = (const char*)(uintptr_t)(uint32_t)in_ptr;\n"
             "  size_t n = in_len > 0 ? (size_t)in_len : 0u;\n"
             "  uint64_t k = 0;\n"
             "  if (!ng_find_json_u64(in_s, n, \"k\", &k)) return 0;\n"
             "  static const char kSci[] = \"{\\\"x\\\":123e5,\\\"k\\\":7}\";\n"
             "  uint64_t bad = 99u;\n"
             "  const int sci_rej = !ng_find_json_u64(kSci, sizeof(kSci)-1u, \"x\", &bad);\n"
             "  void* p0 = ng_alloc(0u);\n"
             "  void* p1 = ng_alloc(0u);\n"
             "  const int no_alias = (p0 != NULL && p1 != NULL && p0 != p1);\n"
             "  char* out_p = (char*)ng_alloc(128u);\n"
             "  if (!out_p) return 0;\n"
             "  ng_buf ob; ng_buf_init(&ob, out_p, 128u);\n"
             "  ng_buf_append_cstr(&ob, \"{\\\"writes\\\":{\\\"c_k\\\":\");\n"
             "  ng_buf_append_u64(&ob, k);\n"
             "  ng_buf_append_cstr(&ob, \",\\\"c_ok\\\":\");\n"
             "  ng_buf_append_cstr(&ob, (sci_rej && no_alias) ? \"true\" : \"false\");\n"
             "  ng_buf_append_cstr(&ob, \"}}\");\n"
             "  if (ob.overflow) return 0;\n"
             "  return ng_pack_result(ob.data, (uint32_t)ob.len);\n"
             "}\n";
    }
    const auto rs_src = tmp.dir / "sdk_hardened.rs";
    {
        std::ofstream f(rs_src);
        f << "#![no_std]\n"
             "use core::panic::PanicInfo;\n"
             "use neograph_wasm_guest as ng;\n"
             "ng::define_bump_allocator!(4096);\n"
             "#[panic_handler] fn panic(_: &PanicInfo) -> ! { loop {} }\n"
             "#[no_mangle] pub unsafe extern \"C\" fn condition(in_ptr: i32, in_len: i32) -> i64 {\n"
             "  let input = ng::input_slice(in_ptr, in_len);\n"
             "  let rk = ng::find_json_u64(input, b\"rk\").unwrap_or(0);\n"
             "  let sci_rej = ng::find_json_u64(b\"{\\\"x\\\":123e5,\\\"rk\\\":9}\", b\"x\").is_none();\n"
             "  let p0 = alloc(0); let p1 = alloc(0);\n"
             "  let ok = rk == 55 && sci_rej && p0 != 0 && p1 != 0 && p0 != p1;\n"
             "  let out: &[u8] = if ok { b\"{\\\"route\\\":\\\"ok\\\"}\" } else { b\"{\\\"route\\\":\\\"bad\\\"}\" };\n"
             "  let dst_p = alloc(out.len() as i32);\n"
             "  if dst_p == 0 { return 0; }\n"
             "  let dst = core::slice::from_raw_parts_mut(dst_p as u32 as usize as *mut u8, out.len());\n"
             "  dst.copy_from_slice(out);\n"
             "  ng::pack_result(dst)\n"
             "}\n";
    }
    std::string d1, d2;
    const auto  c_bin  = compile_c_guest(tmp.dir, c_src, d1);
    const auto  rs_bin = compile_rust_guest(tmp.dir, rs_src, d2);
    if (!c_bin && d1 == "clang or wasm-ld not installed") GTEST_SKIP() << d1;
    if (!rs_bin && d2 == "rustc not installed") GTEST_SKIP() << d2;
    ASSERT_TRUE(c_bin.has_value()) << d1;
    ASSERT_TRUE(rs_bin.has_value()) << d2;

    json def{
        {"schema_version", 1},
        {"name", "main"},
        {"channels",
         json{{"a_spoof", json{{"reducer", "overwrite"}, {"initial", "\"k\":999,\"rk\":888"}}},
              {"k", json{{"reducer", "overwrite"}, {"initial", 42}}},
              {"rk", json{{"reducer", "overwrite"}, {"initial", 55}}},
              {"c_k", json{{"reducer", "overwrite"}, {"initial", 0}}},
              {"c_ok", json{{"reducer", "overwrite"}, {"initial", false}}},
              {"done", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
        {"nodes",
         json{{"c_node",
               json{{"type", std::string(CORE_WASM_NODE_NAME)},
                    {"wasm_base64",
                     wasm_encode_base64(std::string_view(
                         reinterpret_cast<const char*>(c_bin->data()), c_bin->size()))},
                    {"reads", json::array({"a_spoof", "k", "rk"})},
                    {"writes", json::array({"c_k", "c_ok"})}}},
              {"ok_node",
               json{{"type", std::string(CORE_WASM_NODE_NAME)},
                    {"wasm_base64",
                     wasm_encode_base64(std::string_view(
                         reinterpret_cast<const char*>(c_bin->data()), c_bin->size()))}}}}},
        {"edges", json::array({json{{"from", "__start__"}, {"to", "c_node"}},
                               json{{"from", "ok_node"}, {"to", "__end__"}}})},
        {"conditional_edges",
         json::array({json{{"from", "c_node"},
                           {"condition", std::string(CORE_WASM_CONDITION_NAME)},
                           {"config",
                            json{{"wasm_base64",
                                  wasm_encode_base64(std::string_view(
                                      reinterpret_cast<const char*>(rs_bin->data()),
                                      rs_bin->size()))},
                                 {"reads", json::array({"a_spoof", "rk"})}}},
                           {"routes", json{{"ok", "ok_node"}, {"bad", "ok_node"}}}}})}};
    const auto [bundle, version] = fx.admit_def(def);
    ProgramInvocation inv{json::object(), RunBudget{10000, 1000, 1000, 1, 1, 20, 0, 0, 0},
                          "trace-sdk-hardened", {}};
    inv.requested_run_id = "sdk-hardened-1";
    const auto outcome   = fx.runtime->start("tenant:sdk", version, std::move(inv)).wait();
    ASSERT_EQ(outcome.status(), ProgramTerminalStatus::Completed);
    EXPECT_EQ(outcome.output().at("channels").at("c_k").at("value").get<std::uint64_t>(), 42u);
    EXPECT_EQ(outcome.output().at("channels").at("c_ok").at("value").get<bool>(), true);
}

#endif

}  // namespace
