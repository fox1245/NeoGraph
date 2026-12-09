#include <gtest/gtest.h>
#include <zdict.h>
#include <zstd.h>
#include <zstd_errors.h>

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct CCtxDeleter {
    void operator()(ZSTD_CCtx* ctx) const noexcept { ZSTD_freeCCtx(ctx); }
};

struct DCtxDeleter {
    void operator()(ZSTD_DCtx* ctx) const noexcept { ZSTD_freeDCtx(ctx); }
};

struct CDictDeleter {
    void operator()(ZSTD_CDict* dict) const noexcept { ZSTD_freeCDict(dict); }
};

struct DDictDeleter {
    void operator()(ZSTD_DDict* dict) const noexcept { ZSTD_freeDDict(dict); }
};

bool parse_version_number(std::string_view version, unsigned& out) {
    const std::size_t first_dot = version.find('.');
    if (first_dot == std::string_view::npos) return false;
    const std::size_t second_dot = version.find('.', first_dot + 1);
    if (second_dot == std::string_view::npos) return false;
    if (version.find('.', second_dot + 1) != std::string_view::npos) return false;

    const std::string_view parts[3] = {
        version.substr(0, first_dot),
        version.substr(first_dot + 1, second_dot - first_dot - 1),
        version.substr(second_dot + 1),
    };
    unsigned nums[3] = {0, 0, 0};
    for (int i = 0; i < 3; ++i) {
        if (parts[i].empty()) return false;
        const char* begin = parts[i].data();
        const char* end   = begin + parts[i].size();
        auto [ptr, ec]    = std::from_chars(begin, end, nums[i]);
        if (ec != std::errc{} || ptr != end) return false;
    }
    out = nums[0] * 10000u + nums[1] * 100u + nums[2];
    return true;
}

std::string make_record_sample(std::size_t index) {
    return "{\"format\":\"neograph-program-event\",\"version\":2,\"seq\":" +
           std::to_string(index) +
           ",\"run_id\":\"run-" + std::to_string(index % 17) +
           "\",\"kind\":\"step_completed\",\"status\":\"ok\",\"payload\":{\"node\":\"worker_" +
           std::to_string(index % 5) + "\",\"attempt\":1,\"tokens\":" +
           std::to_string(120 + (index * 37) % 400) + "}}";
}

}  // namespace

TEST(ZstdVendor, ReportsPinnedVersion) {
    constexpr std::string_view pinned = NEOGRAPH_ZSTD_PINNED_VERSION;
    unsigned expected_number          = 0;
    ASSERT_TRUE(parse_version_number(pinned, expected_number)) << pinned;

    EXPECT_EQ(ZSTD_versionNumber(), expected_number);
    EXPECT_EQ(static_cast<unsigned>(ZSTD_VERSION_NUMBER), expected_number);
    EXPECT_EQ(std::string_view(ZSTD_versionString()), pinned);
    EXPECT_EQ(std::string_view(ZSTD_VERSION_STRING), pinned);
}

TEST(ZstdVendor, RoundTripsBufferWithoutDictionary) {
    std::string input;
    for (std::size_t i = 0; i < 64; ++i) {
        input += make_record_sample(i);
        input.push_back('\n');
    }

    const std::size_t bound = ZSTD_compressBound(input.size());
    ASSERT_FALSE(ZSTD_isError(bound));

    std::vector<std::uint8_t> compressed(bound);
    const std::size_t compressed_size = ZSTD_compress(
        compressed.data(), compressed.size(), input.data(), input.size(), ZSTD_CLEVEL_DEFAULT);
    ASSERT_FALSE(ZSTD_isError(compressed_size)) << ZSTD_getErrorName(compressed_size);
    EXPECT_LT(compressed_size, input.size());

    const unsigned long long frame_size =
        ZSTD_getFrameContentSize(compressed.data(), compressed_size);
    ASSERT_EQ(frame_size, static_cast<unsigned long long>(input.size()));

    std::string restored(input.size(), '\0');
    const std::size_t restored_size = ZSTD_decompress(
        restored.data(), restored.size(), compressed.data(), compressed_size);
    ASSERT_FALSE(ZSTD_isError(restored_size)) << ZSTD_getErrorName(restored_size);
    ASSERT_EQ(restored_size, input.size());
    EXPECT_EQ(restored, input);
}

TEST(ZstdVendor, RoundTripsBufferWithTrainedDictionary) {
    std::string samples_concat;
    std::vector<std::size_t> sample_sizes;
    sample_sizes.reserve(96);
    for (std::size_t i = 0; i < 96; ++i) {
        std::string sample = make_record_sample(i);
        sample_sizes.push_back(sample.size());
        samples_concat.append(sample);
    }

    std::vector<std::uint8_t> dict_buffer(2048);
    const std::size_t dict_size = ZDICT_trainFromBuffer(
        dict_buffer.data(),
        dict_buffer.size(),
        samples_concat.data(),
        sample_sizes.data(),
        static_cast<unsigned>(sample_sizes.size()));
    ASSERT_FALSE(ZDICT_isError(dict_size)) << ZDICT_getErrorName(dict_size);
    ASSERT_GT(dict_size, 0u);
    EXPECT_NE(ZDICT_getDictID(dict_buffer.data(), dict_size), 0u);

    std::unique_ptr<ZSTD_CCtx, CCtxDeleter> cctx(ZSTD_createCCtx());
    std::unique_ptr<ZSTD_DCtx, DCtxDeleter> dctx(ZSTD_createDCtx());
    ASSERT_NE(cctx, nullptr);
    ASSERT_NE(dctx, nullptr);

    std::unique_ptr<ZSTD_CDict, CDictDeleter> cdict(
        ZSTD_createCDict(dict_buffer.data(), dict_size, ZSTD_CLEVEL_DEFAULT));
    std::unique_ptr<ZSTD_DDict, DDictDeleter> ddict(
        ZSTD_createDDict(dict_buffer.data(), dict_size));
    ASSERT_NE(cdict, nullptr);
    ASSERT_NE(ddict, nullptr);

    const std::string payload = make_record_sample(500);
    std::vector<std::uint8_t> compressed(ZSTD_compressBound(payload.size()));
    const std::size_t compressed_size = ZSTD_compress_usingCDict(
        cctx.get(),
        compressed.data(),
        compressed.size(),
        payload.data(),
        payload.size(),
        cdict.get());
    ASSERT_FALSE(ZSTD_isError(compressed_size)) << ZSTD_getErrorName(compressed_size);

    std::string restored(payload.size(), '\0');
    const std::size_t restored_size = ZSTD_decompress_usingDDict(
        dctx.get(),
        restored.data(),
        restored.size(),
        compressed.data(),
        compressed_size,
        ddict.get());
    ASSERT_FALSE(ZSTD_isError(restored_size)) << ZSTD_getErrorName(restored_size);
    ASSERT_EQ(restored_size, payload.size());
    EXPECT_EQ(restored, payload);

    std::string without_dict(payload.size(), '\0');
    const std::size_t missing_dict_rc = ZSTD_decompress(
        without_dict.data(), without_dict.size(), compressed.data(), compressed_size);
    EXPECT_TRUE(ZSTD_isError(missing_dict_rc));
    EXPECT_EQ(ZSTD_getErrorCode(missing_dict_rc), ZSTD_error_dictionary_wrong);
}

TEST(ZstdVendor, ReportsErrorOnCorruptedInput) {
    const std::string payload = make_record_sample(42) + make_record_sample(43);

    std::unique_ptr<ZSTD_CCtx, CCtxDeleter> cctx(ZSTD_createCCtx());
    ASSERT_NE(cctx, nullptr);
    ASSERT_FALSE(ZSTD_isError(ZSTD_CCtx_setParameter(cctx.get(), ZSTD_c_checksumFlag, 1)));

    std::vector<std::uint8_t> compressed(ZSTD_compressBound(payload.size()));
    const std::size_t compressed_size = ZSTD_compress2(
        cctx.get(), compressed.data(), compressed.size(), payload.data(), payload.size());
    ASSERT_FALSE(ZSTD_isError(compressed_size)) << ZSTD_getErrorName(compressed_size);
    ASSERT_GT(compressed_size, 8u);
    compressed.resize(compressed_size);

    std::vector<std::uint8_t> flipped_checksum = compressed;
    flipped_checksum.back() ^= 0xFFu;
    std::string out(payload.size(), '\0');
    const std::size_t checksum_rc = ZSTD_decompress(
        out.data(), out.size(), flipped_checksum.data(), flipped_checksum.size());
    EXPECT_TRUE(ZSTD_isError(checksum_rc));
    EXPECT_NE(std::string_view(ZSTD_getErrorName(checksum_rc)), std::string_view{});

    std::vector<std::uint8_t> bad_magic = compressed;
    bad_magic[0] ^= 0xFFu;
    const std::size_t magic_rc =
        ZSTD_decompress(out.data(), out.size(), bad_magic.data(), bad_magic.size());
    EXPECT_TRUE(ZSTD_isError(magic_rc));
    EXPECT_EQ(ZSTD_getErrorCode(magic_rc), ZSTD_error_prefix_unknown);

    const std::size_t truncated_rc =
        ZSTD_decompress(out.data(), out.size(), compressed.data(), compressed.size() / 2);
    EXPECT_TRUE(ZSTD_isError(truncated_rc));
}
