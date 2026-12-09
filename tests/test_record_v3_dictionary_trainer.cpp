#include <neograph/json.h>

#include "record_v3_dictionary.h"
#include "record_v3_dictionary_trainer_status.h"
#include "sha256.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace trainer_status = neograph::tests::record_v3_trainer_status;

namespace {

std::string make_sample(std::size_t index) {
    return "{\"format\":\"neograph-program-event\",\"version\":2,\"seq\":" + std::to_string(index) +
           ",\"run_id\":\"run-" + std::to_string(index % 17) + "\",\"payload\":{\"node\":\"worker_" +
           std::to_string(index % 5) + "\",\"attempt\":1,\"tokens\":" +
           std::to_string(120 + (index * 37) % 400) + "}}";
}

std::string sha256_lower_hex(std::string_view bytes) {
    const auto digest = neograph::detail::sha256_digest(bytes);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(digest.size() * 2);
    for (const std::uint8_t byte : digest) {
        out.push_back(kHex[byte >> 4u]);
        out.push_back(kHex[byte & 0x0fu]);
    }
    return out;
}

class TempDir {
public:
    TempDir() {
#if defined(_WIN32)
        const auto pid = static_cast<unsigned long>(_getpid());
#else
        const auto pid = static_cast<unsigned long>(::getpid());
#endif
        static unsigned long counter = 0;
        const auto           base    = fs::temp_directory_path();
        for (int attempt = 0; attempt < 1000; ++attempt) {
            ++counter;
            fs::path candidate =
                base / ("neograph-record-v3-trainer-" + std::to_string(pid) + "-" + std::to_string(counter));
            std::error_code ec;
            if (fs::create_directory(candidate, ec)) {
                path_ = std::move(candidate);
                return;
            }
        }
        throw std::runtime_error("failed to create temporary directory");
    }
    ~TempDir() {
        if (!path_.empty()) {
            std::error_code ec;
            fs::remove_all(path_, ec);
        }
    }
    TempDir(const TempDir&)            = delete;
    TempDir& operator=(const TempDir&) = delete;
    [[nodiscard]] const fs::path& path() const noexcept { return path_; }

private:
    fs::path path_;
};

std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void write_samples(const fs::path& directory, std::size_t count) {
    std::error_code ec;
    fs::create_directories(directory, ec);
    if (ec) throw std::runtime_error("failed to create samples directory");
    for (std::size_t index = 0; index < count; ++index) {
        std::ofstream out(directory / ("sample-" + std::to_string(index) + ".txt"),
                          std::ios::binary | std::ios::trunc);
        if (!out) throw std::runtime_error("failed to create sample file");
        out << make_sample(index);
        if (!out) throw std::runtime_error("failed to write sample file");
    }
}

std::string shell_quote(std::string value) {
#if defined(_WIN32)
    std::string quoted = "\"";
    for (const char character : value) {
        if (character == '"') quoted += "\\\"";
        else quoted += character;
    }
    quoted += '"';
#else
    std::string quoted = "'";
    for (const char character : value) {
        if (character == '\'') quoted += "'\\''";
        else quoted += character;
    }
    quoted += '\'';
#endif
    return quoted;
}

int process_exit_code(int status) {
    if (status == -1) return -1;
#if defined(_WIN32)
    return status;
#else
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
#endif
}

struct RunResult {
    int         exit_code = 0;
    std::string stdout_text;
    std::string stderr_text;
};

RunResult run_trainer(const std::vector<std::string>& arguments) {
    const TempDir dir;
    const auto    stdout_path = dir.path() / "stdout.txt";
    const auto    stderr_path = dir.path() / "stderr.txt";

    std::string command = shell_quote(NEOGRAPH_TRAINER_PATH);
    for (const auto& argument : arguments) {
        command += " " + shell_quote(argument);
    }
    command += " > " + shell_quote(stdout_path.string()) + " 2> " + shell_quote(stderr_path.string());

#if defined(_WIN32)
    command = "\"" + command + "\"";
#endif
    const int status = std::system(command.c_str());
    RunResult result;
    result.exit_code    = process_exit_code(status);
    result.stdout_text  = read_file(stdout_path);
    result.stderr_text  = read_file(stderr_path);
    return result;
}

std::vector<std::string> training_arguments(const fs::path& samples, const fs::path& out) {
    return {"--samples", samples.string(), "--capacity", "2048", "--id", "42002", "--level", "3",
            "--d", "8", "--f", "20", "--steps", "4", "--accel", "1", "--out", out.string()};
}

void set_option(std::vector<std::string>& arguments, std::string_view option, std::string value) {
    for (std::size_t index = 0; index + 1 < arguments.size(); index += 2) {
        if (std::string_view(arguments[index]) == option) {
            arguments[index + 1] = std::move(value);
            return;
        }
    }
    throw std::runtime_error("option is not present");
}

}  // namespace

TEST(RecordV3DictionaryTrainer, WritesTheSameDictionaryTwice) {
    const TempDir root;
    const auto    samples = root.path() / "samples";
    write_samples(samples, 96);
    const auto first  = root.path() / "first.zdict";
    const auto second = root.path() / "second.zdict";

    const auto first_run = run_trainer(training_arguments(samples, first));
    ASSERT_EQ(first_run.exit_code, trainer_status::success) << first_run.stderr_text;
    const auto second_run = run_trainer(training_arguments(samples, second));
    ASSERT_EQ(second_run.exit_code, trainer_status::success) << second_run.stderr_text;

    const std::string first_bytes  = read_file(first);
    const std::string second_bytes = read_file(second);
    EXPECT_FALSE(first_bytes.empty());
    EXPECT_EQ(first_bytes, second_bytes);
}

TEST(RecordV3DictionaryTrainer, PrintsTheEntryOfTheFileItWrites) {
    const TempDir root;
    const auto    samples = root.path() / "samples";
    write_samples(samples, 96);
    const auto out = root.path() / "trained.zdict";

    const auto run = run_trainer(training_arguments(samples, out));
    ASSERT_EQ(run.exit_code, trainer_status::success) << run.stderr_text;

    const std::string bytes = read_file(out);
    ASSERT_FALSE(bytes.empty());

    const auto parsed = neograph::json::parse(run.stdout_text);
    ASSERT_TRUE(parsed.is_object());
    EXPECT_EQ(parsed["id"].get<unsigned>(), 42002u);
    EXPECT_EQ(parsed["byte_length"].get<unsigned long long>(), bytes.size());
    EXPECT_EQ(parsed["sha256"].get<std::string>(), sha256_lower_hex(bytes));
    EXPECT_EQ(parsed["d"].get<unsigned>(), 8u);
    EXPECT_EQ(parsed["f"].get<unsigned>(), 20u);
    EXPECT_EQ(parsed["steps"].get<unsigned>(), 4u);
    EXPECT_EQ(parsed["accel"].get<unsigned>(), 1u);
    EXPECT_GT(parsed["k"].get<unsigned>(), 0u);

    neograph::program::detail::record_v3::DictionaryEntry entry;
    entry.id          = parsed["id"].get<unsigned>();
    entry.sha256      = parsed["sha256"].get<std::string>();
    entry.byte_length = parsed["byte_length"].get<unsigned long long>();

    neograph::program::detail::record_v3::DictionarySet dictionaries;
    EXPECT_NO_THROW(dictionaries.add(entry, bytes));
}

TEST(RecordV3DictionaryTrainer, RefusesAMissingSamplesDirectory) {
    const TempDir root;
    const auto    out = root.path() / "out.zdict";

    const auto run = run_trainer(training_arguments(root.path() / "missing", out));
    EXPECT_EQ(run.exit_code, trainer_status::samples_directory);
    EXPECT_FALSE(run.stderr_text.empty());
    EXPECT_FALSE(fs::exists(out));
}

TEST(RecordV3DictionaryTrainer, RefusesAnEmptySamplesDirectory) {
    const TempDir root;
    const auto    samples = root.path() / "empty";
    std::filesystem::create_directories(samples);
    const auto out = root.path() / "out.zdict";

    const auto run = run_trainer(training_arguments(samples, out));
    EXPECT_EQ(run.exit_code, trainer_status::samples_directory);
    EXPECT_FALSE(run.stderr_text.empty());
    EXPECT_FALSE(fs::exists(out));
}

TEST(RecordV3DictionaryTrainer, RefusesACapacityTheLibraryRefuses) {
    const TempDir root;
    const auto    samples = root.path() / "samples";
    write_samples(samples, 96);
    const auto out = root.path() / "out.zdict";

    auto arguments = training_arguments(samples, out);
    set_option(arguments, "--capacity", "8");
    const auto run = run_trainer(arguments);
    EXPECT_EQ(run.exit_code, trainer_status::training_refused);
    EXPECT_FALSE(run.stderr_text.empty());
    EXPECT_FALSE(fs::exists(out));
}

TEST(RecordV3DictionaryTrainer, RefusesANonNumericArgument) {
    const TempDir root;
    const auto    samples = root.path() / "samples";
    write_samples(samples, 96);
    const auto out = root.path() / "out.zdict";

    for (const char* option : {"--capacity", "--id", "--level", "--d", "--f", "--steps", "--accel"}) {
        auto arguments = training_arguments(samples, out);
        set_option(arguments, option, "many");
        const auto run = run_trainer(arguments);
        EXPECT_EQ(run.exit_code, trainer_status::bad_argument) << option;
        EXPECT_FALSE(run.stderr_text.empty()) << option;
    }
}

TEST(RecordV3DictionaryTrainer, RefusesAZeroDictionaryId) {
    const TempDir root;
    const auto    samples = root.path() / "samples";
    write_samples(samples, 96);
    const auto out = root.path() / "out.zdict";

    auto arguments = training_arguments(samples, out);
    set_option(arguments, "--id", "0");
    const auto run = run_trainer(arguments);
    EXPECT_EQ(run.exit_code, trainer_status::bad_argument);
    EXPECT_FALSE(run.stderr_text.empty());
    EXPECT_FALSE(fs::exists(out));
}

TEST(RecordV3DictionaryTrainer, AcceptsZeroCoverParametersAsDefaults) {
    const TempDir root;
    const auto    samples = root.path() / "samples";
    write_samples(samples, 96);
    const auto out = root.path() / "trained.zdict";

    auto arguments = training_arguments(samples, out);
    set_option(arguments, "--d", "0");
    set_option(arguments, "--f", "0");
    set_option(arguments, "--steps", "0");
    set_option(arguments, "--accel", "0");
    const auto run = run_trainer(arguments);
    ASSERT_EQ(run.exit_code, trainer_status::success) << run.stderr_text;

    const auto parsed = neograph::json::parse(run.stdout_text);
    ASSERT_TRUE(parsed.is_object());
    const unsigned used_d = parsed["d"].get<unsigned>();
    EXPECT_TRUE(used_d == 6u || used_d == 8u);
    EXPECT_EQ(parsed["f"].get<unsigned>(), 20u);
    EXPECT_EQ(parsed["steps"].get<unsigned>(), 40u);
    EXPECT_EQ(parsed["accel"].get<unsigned>(), 1u);
    EXPECT_GT(parsed["k"].get<unsigned>(), 0u);
}

TEST(RecordV3DictionaryTrainer, RefusesCoverParametersTheLibraryRefuses) {
    const TempDir root;
    const auto    samples = root.path() / "samples";
    write_samples(samples, 96);
    const auto out = root.path() / "out.zdict";

    struct ParameterCase {
        const char* option;
        const char* value;
    };
    const ParameterCase cases[] = {
        {"--d", "7"},
        {"--d", "16"},
        {"--accel", "11"},
    };
    for (const auto& parameter : cases) {
        auto arguments = training_arguments(samples, out);
        set_option(arguments, parameter.option, parameter.value);
        const auto run = run_trainer(arguments);
        EXPECT_EQ(run.exit_code, trainer_status::training_refused)
            << parameter.option << " " << parameter.value;
        EXPECT_FALSE(run.stderr_text.empty()) << parameter.option << " " << parameter.value;
        EXPECT_FALSE(fs::exists(out));
    }
}

TEST(RecordV3DictionaryTrainer, RefusesAnOutputThatCannotBeWritten) {
    const TempDir root;
    const auto    samples = root.path() / "samples";
    write_samples(samples, 96);
    const auto out = root.path() / "missing-directory" / "out.zdict";

    const auto run = run_trainer(training_arguments(samples, out));
    EXPECT_EQ(run.exit_code, trainer_status::output_failure);
    EXPECT_FALSE(run.stderr_text.empty());
    EXPECT_FALSE(fs::exists(out));

    auto temporary = out;
    temporary += ".tmp";
    EXPECT_FALSE(fs::exists(temporary));
}

TEST(RecordV3DictionaryTrainer, RemovesTheTemporaryFileWhenTheOutputCannotBeReplaced) {
    const TempDir root;
    const auto    samples = root.path() / "samples";
    write_samples(samples, 96);
    const auto out = root.path() / "out.zdict";
    std::filesystem::create_directory(out);

    const auto run = run_trainer(training_arguments(samples, out));
    EXPECT_EQ(run.exit_code, trainer_status::output_failure);
    EXPECT_FALSE(run.stderr_text.empty());
    EXPECT_TRUE(fs::is_directory(out));

    auto temporary = out;
    temporary += ".tmp";
    EXPECT_FALSE(fs::exists(temporary));
}
