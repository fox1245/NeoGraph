// Built independently of NeoGraph's C++ ABI. Each library owns its guest,
// validated operation names, Skill and stateless worker source.
#include <neograph/plugin_abi.h>
#include "plugin_data.h"
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace fs = std::filesystem;
using namespace std::chrono_literals;
namespace {
template<std::size_t N>
constexpr neograph_plugin_byte_span_v1 span(const uint8_t (&b)[N]) { return {b, N}; }

struct Invocation {
    fs::path dir;
    Invocation() {
        std::random_device rd;
        dir = fs::temp_directory_path() / ("ng-worker-" + std::to_string(rd()) + "-" +
                                           std::to_string(rd()));
        if (!fs::create_directory(dir)) throw std::runtime_error("worker directory exists");
#ifndef _WIN32
        fs::permissions(dir, fs::perms::owner_all);
#endif
    }
    ~Invocation() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    void write(const char* name, neograph_plugin_byte_span_v1 data) const {
        std::ofstream f(dir / name, std::ios::binary);
        f.exceptions(std::ios::badbit | std::ios::failbit);
        f.write(reinterpret_cast<const char*>(data.data), data.size);
        f.close();
    }
};

// Direct argv only. The worker receives data in private files and polls a
// cooperative cancellation marker while waiting for the external runtime.
int launch(const fs::path& dir, const neograph_plugin_cancellation_v1* token) {
    const auto script = dir / "worker.py";
#ifdef _WIN32
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    std::wstring cmd = L"python.exe -I -X utf8 \"" + script.wstring() + L"\"";
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                        &startup, &process))
        throw std::runtime_error("Python 3 is required");
    CloseHandle(process.hThread);
#else
    pid_t pid;
    std::string path = script.string();
    char python[] = "python3", isolated[] = "-I", option[] = "-X", utf8[] = "utf8";
    char* argv[] = {python, isolated, option, utf8, path.data(), nullptr};
    if (posix_spawnp(&pid, python, nullptr, nullptr, argv, environ) != 0)
        throw std::runtime_error("Python 3 is required");
#endif
    auto until = std::chrono::steady_clock::now() + 150s;
    bool stopping = false;
    for (;;) {
#ifdef _WIN32
        if (WaitForSingleObject(process.hProcess, 50) == WAIT_OBJECT_0) {
            DWORD rc = 1;
            GetExitCodeProcess(process.hProcess, &rc);
            CloseHandle(process.hProcess);
            return stopping ? -1 : static_cast<int>(rc);
        }
#else
        int status{};
        const auto rc = waitpid(pid, &status, WNOHANG);
        if (rc == pid) return !stopping && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if (rc < 0 && errno != EINTR) return -1;
        std::this_thread::sleep_for(50ms);
#endif
        auto now = std::chrono::steady_clock::now();
        if (!stopping && (now >= until ||
            (token && token->is_cancel_requested && token->is_cancel_requested(token->userdata)))) {
            std::ofstream(dir / "cancel").close();
            stopping = true;
            until = now + 10s;
        } else if (stopping && now >= until) {
#ifdef _WIN32
            TerminateProcess(process.hProcess, 1);
            WaitForSingleObject(process.hProcess, INFINITE);
            CloseHandle(process.hProcess);
#else
            kill(pid, SIGKILL);
            while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
#endif
            return -1;
        }
    }
}

void release(void*, const uint8_t* p, size_t) { delete[] p; }

void copy_bytes(neograph_plugin_owned_bytes_v1* out, const std::string& s) {
    auto* p = new uint8_t[s.size()];
    std::memcpy(p, s.data(), s.size());
    *out = {p, s.size(), nullptr, release};
}

int32_t invoke(void*, const neograph_plugin_wasm_host_op_request_v1* req,
               neograph_plugin_owned_bytes_v1* out, neograph_plugin_owned_bytes_v1* error) noexcept {
    try {
        Invocation tmp;
        tmp.write("worker.py", span(worker));
        tmp.write("op", req->op_name_utf8);
        tmp.write("request.json", req->args_json);
        const auto rc = launch(tmp.dir, req->cancellation);
        if (rc < 0) return NEOGRAPH_PLUGIN_ERR_CANCELLED;
        const auto result = tmp.dir / "result.json";
        if (rc || !fs::exists(result) || fs::file_size(result) > 60000)
            throw std::runtime_error("Plugin worker failed or exceeded observation budget");
        std::ifstream f(result, std::ios::binary);
        std::string bytes{std::istreambuf_iterator<char>(f), {}};
        if (bytes.empty()) throw std::runtime_error("No plugin result");
        copy_bytes(out, bytes);
        return NEOGRAPH_PLUGIN_OK;
    } catch (const std::exception& e) {
        try { copy_bytes(error, e.what()); } catch (...) {}
    } catch (...) {}
    return NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
}

constexpr neograph_plugin_wasm_host_pack_descriptor_v1 pack = {
    NEOGRAPH_PLUGIN_ABI_V1, sizeof(neograph_plugin_wasm_host_pack_descriptor_v1),
    span(capability), span(capability), 0, 0, nullptr, invoke, nullptr};
} // namespace

extern "C" NEOGRAPH_PLUGIN_EXPORT int32_t neograph_plugin_entry_v1(
    uint32_t abi, neograph_plugin_descriptor_v1* out, neograph_plugin_owned_bytes_v1*) {
    if (abi != NEOGRAPH_PLUGIN_ABI_V1 || !out) return NEOGRAPH_PLUGIN_ERR_UNSUPPORTED_ABI;
    *out = {};
    out->abi_version = abi;
    out->struct_size = sizeof(*out);
    out->plugin_name_utf8 = span(plugin_id);
    out->plugin_version_utf8 = span(plugin_version);
    return NEOGRAPH_PLUGIN_OK;
}

extern "C" NEOGRAPH_PLUGIN_EXPORT int32_t neograph_plugin_query_resources_v1(
    uint32_t abi, void*, neograph_plugin_resources_v1* out) {
    if (abi != NEOGRAPH_PLUGIN_ABI_V1 || !out) return NEOGRAPH_PLUGIN_ERR_UNSUPPORTED_ABI;
    *out = {abi, sizeof(*out), span(manifest), span(skill), span(module), &pack, 1};
    return NEOGRAPH_PLUGIN_OK;
}
