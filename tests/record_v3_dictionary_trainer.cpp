// Trains one zstd dictionary from the regular files of a directory and writes it to a file. The dictionary id,
// compression level and cover parameters are the ones the command line names, and the digest, length and parameters
// printed on stdout describe the bytes written.
#define ZDICT_STATIC_LINKING_ONLY
#include <zdict.h>
#include <zstd.h>

#include "record_v3_dictionary_trainer_status.h"
#include "sha256.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

namespace status = neograph::tests::record_v3_trainer_status;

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

bool byte_less(std::string_view left, std::string_view right) {
    return std::lexicographical_compare(
        left.begin(), left.end(), right.begin(), right.end(),
        [](char a, char b) { return static_cast<unsigned char>(a) < static_cast<unsigned char>(b); });
}

template <typename T>
bool parse_number(std::string_view text, T& value) {
    const char* const begin  = text.data();
    const char* const end    = text.data() + text.size();
    const auto        parsed = std::from_chars(begin, end, value);
    return parsed.ec == std::errc() && parsed.ptr == end;
}

int refuse_argument(const char* option, std::string_view value) {
    std::fprintf(stderr, "invalid %s: %.*s\n", option, static_cast<int>(value.size()), value.data());
    return status::bad_argument;
}

void remove_if_present(const std::filesystem::path& path) {
    std::error_code error;
    std::filesystem::remove(path, error);
}

}  // namespace

int main(int argc, char** argv) {
    try {
        std::string   samples_directory;
        std::string   out_path;
        std::size_t   capacity = 0;
        std::uint32_t id       = 0;
        int           level    = 0;
        unsigned      d        = 0;
        unsigned      f        = 0;
        unsigned      steps    = 0;
        unsigned      accel    = 0;
        bool          have_samples  = false;
        bool          have_capacity = false;
        bool          have_id       = false;
        bool          have_level    = false;
        bool          have_out      = false;
        bool          have_d        = false;
        bool          have_f        = false;
        bool          have_steps    = false;
        bool          have_accel    = false;

        int index = 1;
        for (; index + 1 < argc; index += 2) {
            const std::string_view option = argv[index];
            const std::string_view value  = argv[index + 1];
            if (option == "--samples") {
                samples_directory.assign(value);
                have_samples = true;
            } else if (option == "--capacity") {
                if (!parse_number(value, capacity)) return refuse_argument("--capacity", value);
                have_capacity = true;
            } else if (option == "--id") {
                if (!parse_number(value, id)) return refuse_argument("--id", value);
                have_id = true;
            } else if (option == "--level") {
                if (!parse_number(value, level)) return refuse_argument("--level", value);
                have_level = true;
            } else if (option == "--d") {
                if (!parse_number(value, d)) return refuse_argument("--d", value);
                have_d = true;
            } else if (option == "--f") {
                if (!parse_number(value, f)) return refuse_argument("--f", value);
                have_f = true;
            } else if (option == "--steps") {
                if (!parse_number(value, steps)) return refuse_argument("--steps", value);
                have_steps = true;
            } else if (option == "--accel") {
                if (!parse_number(value, accel)) return refuse_argument("--accel", value);
                have_accel = true;
            } else if (option == "--out") {
                out_path.assign(value);
                have_out = true;
            } else {
                std::fprintf(stderr, "unknown option: %.*s\n", static_cast<int>(option.size()), option.data());
                return status::bad_argument;
            }
        }
        if (index < argc) {
            std::fprintf(stderr, "missing value for %s\n", argv[index]);
            return status::bad_argument;
        }
        if (!(have_samples && have_capacity && have_id && have_level && have_d && have_f && have_steps &&
              have_accel && have_out)) {
            std::fprintf(stderr,
                         "usage: --samples <directory> --capacity <bytes> --id <number> --level <number> "
                         "--d <number> --f <number> --steps <number> --accel <number> --out <file>\n");
            return status::bad_argument;
        }
        if (id == 0) {
            std::fprintf(stderr, "the dictionary id must not be zero\n");
            return status::bad_argument;
        }

        std::error_code error;
        if (!std::filesystem::is_directory(samples_directory, error) || error) {
            std::fprintf(stderr, "samples directory is missing: %s\n", samples_directory.c_str());
            return status::samples_directory;
        }

        std::vector<std::filesystem::path> files;
        for (std::filesystem::directory_iterator it(samples_directory, error), end; !error && it != end;
             it.increment(error)) {
            if (it->is_regular_file(error)) {
                files.push_back(it->path());
            }
            if (error) break;
        }
        if (error) {
            std::fprintf(stderr, "cannot read samples directory: %s\n", samples_directory.c_str());
            return status::samples_directory;
        }
        if (files.empty()) {
            std::fprintf(stderr, "samples directory holds no regular file: %s\n", samples_directory.c_str());
            return status::samples_directory;
        }
        std::sort(files.begin(), files.end(), [](const auto& left, const auto& right) {
            return byte_less(left.filename().string(), right.filename().string());
        });

        std::string              samples;
        std::vector<std::size_t> sample_sizes;
        sample_sizes.reserve(files.size());
        for (const auto& file : files) {
            std::ifstream in(file, std::ios::binary);
            if (!in) {
                std::fprintf(stderr, "cannot read sample: %s\n", file.string().c_str());
                return status::samples_directory;
            }
            std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (in.bad()) {
                std::fprintf(stderr, "cannot read sample: %s\n", file.string().c_str());
                return status::samples_directory;
            }
            sample_sizes.push_back(bytes.size());
            samples.append(bytes);
        }
        if (sample_sizes.size() > std::numeric_limits<unsigned>::max()) {
            std::fprintf(stderr, "too many sample files\n");
            return status::samples_directory;
        }

        ZDICT_fastCover_params_t parameters{};
        parameters.d                        = d;
        parameters.f                        = f;
        parameters.steps                    = steps;
        parameters.accel                    = accel;
        // A single worker thread keeps the trained bytes independent of thread scheduling.
        parameters.nbThreads                = 1;
        parameters.zParams.compressionLevel = level;
        parameters.zParams.notificationLevel = 0;
        parameters.zParams.dictID            = id;

        std::vector<char> dictionary(capacity);
        const std::size_t size = ZDICT_optimizeTrainFromBuffer_fastCover(
            dictionary.data(), dictionary.size(), samples.data(), sample_sizes.data(),
            static_cast<unsigned>(sample_sizes.size()), &parameters);
        if (ZDICT_isError(size)) {
            std::fprintf(stderr, "%s\n", ZDICT_getErrorName(size));
            return status::training_refused;
        }
        dictionary.resize(size);

        const std::uint32_t dictionary_id = ZSTD_getDictID_fromDict(dictionary.data(), dictionary.size());
        if (dictionary_id != id) {
            std::fprintf(stderr, "the trained dictionary carries id %u, not %u\n",
                         static_cast<unsigned>(dictionary_id), static_cast<unsigned>(id));
            return status::training_refused;
        }
        const std::string sha256 = sha256_lower_hex(std::string_view(dictionary.data(), dictionary.size()));

        const std::filesystem::path out_file(out_path);
        std::filesystem::path       temporary = out_file;
        temporary += ".tmp";

        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        if (!out) {
            remove_if_present(temporary);
            std::fprintf(stderr, "cannot write dictionary: %s\n", temporary.string().c_str());
            return status::output_failure;
        }
        out.write(dictionary.data(), static_cast<std::streamsize>(dictionary.size()));
        out.close();
        if (!out) {
            remove_if_present(temporary);
            std::fprintf(stderr, "cannot write dictionary: %s\n", temporary.string().c_str());
            return status::output_failure;
        }

        std::error_code rename_error;
        std::filesystem::rename(temporary, out_file, rename_error);
        if (rename_error) {
            remove_if_present(temporary);
            std::fprintf(stderr, "cannot write dictionary: %s\n", out_file.string().c_str());
            return status::output_failure;
        }

        std::printf("{\"id\":%u,\"sha256\":\"%s\",\"byte_length\":%llu,\"d\":%u,\"f\":%u,\"steps\":%u,"
                    "\"accel\":%u,\"k\":%u}\n",
                    static_cast<unsigned>(dictionary_id), sha256.c_str(),
                    static_cast<unsigned long long>(dictionary.size()), parameters.d, parameters.f,
                    parameters.steps, parameters.accel, parameters.k);
        return status::success;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return status::internal_error;
    }
}
