#define ZSTD_STATIC_LINKING_ONLY
#include "record_v3_codec.h"

#include <zstd.h>

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace neograph::program::detail::record_v3 {
namespace {

[[noreturn]] void fail(RecordV3ErrorCode code, std::string_view detail) {
    std::string message(to_string(code));
    message.append(": ");
    message.append(detail);
    throw RecordV3Error(code, message);
}

/// A library error, reported with `code`, except an allocation the library could not make, which is
/// AllocationFailed whatever the call: the process could not allocate, and nothing is said about the input.
[[noreturn]] void fail_library(RecordV3ErrorCode code, std::string_view what, std::size_t result) {
    std::string message(what);
    message.append(": ");
    message.append(ZSTD_getErrorName(result));
    fail(ZSTD_getErrorCode(result) == ZSTD_error_memory_allocation ? RecordV3ErrorCode::AllocationFailed : code,
         message);
}

struct CCtxDeleter {
    void operator()(ZSTD_CCtx* context) const noexcept { ZSTD_freeCCtx(context); }
};

struct DCtxDeleter {
    void operator()(ZSTD_DCtx* context) const noexcept { ZSTD_freeDCtx(context); }
};

using CCtxPtr = std::unique_ptr<ZSTD_CCtx, CCtxDeleter>;
using DCtxPtr = std::unique_ptr<ZSTD_DCtx, DCtxDeleter>;

void check(const ZSTD_bounds& bounds, std::string_view what) {
    if (ZSTD_isError(bounds.error)) {
        fail_library(RecordV3ErrorCode::BadProfile, what, bounds.error);
    }
}

/// The decompression call's result; an error is the library refusing the bytes, except a window above the declared
/// bound, which is the profile's refusal, and an allocation the library could not make (fail_library).
void check_stored(std::size_t result, std::string_view what) {
    if (ZSTD_isError(result)) {
        if (ZSTD_getErrorCode(result) == ZSTD_error_frameParameter_windowTooLarge) {
            fail_library(RecordV3ErrorCode::BadProfile, what, result);
        }
        fail_library(RecordV3ErrorCode::CorruptBody, what, result);
    }
}

bool declares_container_version(const ContainerRules& rules, std::uint64_t version) noexcept {
    return std::find(rules.container_versions.begin(), rules.container_versions.end(), version) !=
           rules.container_versions.end();
}

}  // namespace

struct FrameCompressor::Impl {
    // Declared before the context, so a set this compressor shares is released after the context that references
    // its digested dictionary.
    std::shared_ptr<const DictionarySet> owner;
    const DictionarySet*                 built_from = nullptr;
    CCtxPtr                              context;
    CodecSettings                        settings;
    std::uint32_t                        dictionary = 0;
    std::uint64_t                        next_position = 0;
    std::optional<std::uint64_t>         frame_profile;
    bool                                 frame_ended = false;
    bool                                 broken = false;
    bool                                 fail_next = false;
    std::size_t                          compression_calls = 0;
    std::string                          output;
};

struct ContextCache::Impl {
    struct Entry {
        StreamPosition  position;
        FrameCompressor context;
        std::uint64_t   memory = 0;
        std::uint64_t   last_used = 0;
    };

    std::shared_ptr<const DictionarySet> dictionaries;
    std::uint64_t                        budget = 0;
    std::mutex                           mutex;
    std::map<std::string, Entry>         entries;
    std::uint64_t                        bytes = 0;
    std::uint64_t                        use_sequence = 0;
    std::size_t                          hits = 0;
    std::size_t                          misses = 0;
    std::size_t                          evictions = 0;

    void evict_one() {
        auto victim = entries.begin();
        for (auto it = std::next(victim); it != entries.end(); ++it) {
            if (it->second.last_used < victim->second.last_used ||
                (it->second.last_used == victim->second.last_used && it->first < victim->first)) {
                victim = it;
            }
        }
        bytes -= victim->second.memory;
        entries.erase(victim);
        ++evictions;
    }
};

/// The writer's access to the parts of a compressor and a cache that only it sets: the set a compressor it builds
/// shares ownership of, the profile of a re-fed or cached frame, and the cache's set.
struct CodecAccess {
    static void share_set(FrameCompressor& compressor, std::shared_ptr<const DictionarySet> owner) noexcept {
        if (compressor.impl_) {
            compressor.impl_->owner = std::move(owner);
        }
    }
    static void set_frame_profile(FrameCompressor& compressor, std::uint64_t profile_id) noexcept {
        if (compressor.impl_) {
            compressor.impl_->frame_profile = profile_id;
        }
    }
    static std::shared_ptr<const DictionarySet> cache_set(const ContextCache& cache) {
        if (!cache.impl_) {
            fail(RecordV3ErrorCode::FrameBroken, "the cache was moved from and holds no dictionaries");
        }
        return cache.impl_->dictionaries;
    }
};

void validate_codec_settings(const CodecSettings& settings) {
    const ZSTD_bounds level_bounds = ZSTD_cParam_getBounds(ZSTD_c_compressionLevel);
    check(level_bounds, "compression level bounds");
    if (settings.level < level_bounds.lowerBound || settings.level > level_bounds.upperBound) {
        fail(RecordV3ErrorCode::BadProfile, "the compression level is outside the library's bounds");
    }
    const ZSTD_bounds window_bounds = ZSTD_cParam_getBounds(ZSTD_c_windowLog);
    check(window_bounds, "window log bounds");
    if (settings.window_log < static_cast<std::uint64_t>(window_bounds.lowerBound) ||
        settings.window_log > static_cast<std::uint64_t>(window_bounds.upperBound)) {
        fail(RecordV3ErrorCode::BadProfile, "the window log is outside the library's bounds");
    }
    const ZSTD_bounds decoder_window_bounds = ZSTD_dParam_getBounds(ZSTD_d_windowLogMax);
    check(decoder_window_bounds, "decoder window log bounds");
    if (settings.window_log < static_cast<std::uint64_t>(decoder_window_bounds.lowerBound) ||
        settings.window_log > static_cast<std::uint64_t>(decoder_window_bounds.upperBound)) {
        fail(RecordV3ErrorCode::BadProfile, "the window log is outside the bounds the decoder accepts");
    }
    if (settings.restart_frame_k == 0) {
        fail(RecordV3ErrorCode::BadProfile, "restart_frame_k must be non-zero");
    }
}

FrameCompressor::FrameCompressor(const DictionarySet& dictionaries, std::uint32_t dictionary_id,
                                 const CodecSettings& settings)
    : impl_(std::make_unique<Impl>()) {
    validate_codec_settings(settings);
    const ZSTD_CDict* dictionary = dictionaries.compression_dictionary(dictionary_id, settings.level);
    impl_->built_from = &dictionaries;
    impl_->settings   = settings;
    impl_->dictionary = dictionary_id;
    impl_->context.reset(ZSTD_createCCtx());
    if (!impl_->context) {
        fail(RecordV3ErrorCode::AllocationFailed, "the library could not create a compression context");
    }
    const std::size_t window = ZSTD_CCtx_setParameter(impl_->context.get(), ZSTD_c_windowLog,
                                                      static_cast<int>(settings.window_log));
    if (ZSTD_isError(window)) {
        fail_library(RecordV3ErrorCode::BadProfile, "window log", window);
    }
    const std::size_t reset = ZSTD_CCtx_reset(impl_->context.get(), ZSTD_reset_session_only);
    if (ZSTD_isError(reset)) {
        fail_library(RecordV3ErrorCode::BadProfile, "frame start reset", reset);
    }
    const std::size_t referenced = ZSTD_CCtx_refCDict(impl_->context.get(), dictionary);
    if (ZSTD_isError(referenced)) {
        fail_library(RecordV3ErrorCode::BadProfile, "compression dictionary", referenced);
    }
}

FrameCompressor::~FrameCompressor() = default;
FrameCompressor::FrameCompressor(FrameCompressor&& other) noexcept = default;
FrameCompressor& FrameCompressor::operator=(FrameCompressor&& other) noexcept = default;

std::string FrameCompressor::append(std::uint64_t index_in_frame, std::string_view raw_body) {
    if (!impl_) {
        fail(RecordV3ErrorCode::FrameBroken, "the compressor was moved from and has no context");
    }
    Impl& impl = *impl_;
    if (impl.broken) {
        fail(RecordV3ErrorCode::FrameBroken, "the frame's context failed and cannot continue");
    }
    if (impl.frame_ended || index_in_frame != impl.next_position) {
        fail(RecordV3ErrorCode::FrameBroken, "the segment position is not the frame's next position");
    }
    const bool        last        = index_in_frame == impl.settings.restart_frame_k - 1;
    const std::size_t bound       = ZSTD_compressBound(raw_body.size());
    if (ZSTD_isError(bound)) {
        fail_library(RecordV3ErrorCode::BodyTooLarge, "compression bound", bound);
    }
    const std::size_t out_size = ZSTD_CStreamOutSize();
    if (ZSTD_isError(out_size) || bound > std::numeric_limits<std::size_t>::max() - out_size) {
        fail(RecordV3ErrorCode::BodyTooLarge, "the compression output does not fit the addressable size");
    }
    const std::size_t need = bound + out_size;
    if (impl.output.size() < need) {
        impl.output.resize(need);
    }
    ZSTD_inBuffer  input{raw_body.data(), raw_body.size(), 0};
    ZSTD_outBuffer output{impl.output.data(), impl.output.size(), 0};
    const ZSTD_EndDirective operation = last ? ZSTD_e_end : ZSTD_e_flush;
    // From the first call the context may be mid-frame, so any throw leaves it unable to continue.
    impl.broken = true;
    for (;;) {
        if (impl.fail_next) {
            impl.fail_next = false;
            const std::size_t simulated =
                static_cast<std::size_t>(0) - static_cast<std::size_t>(ZSTD_error_memory_allocation);
            fail_library(RecordV3ErrorCode::BadProfile, "segment compression", simulated);
        }
        ++impl.compression_calls;
        const std::size_t result = ZSTD_compressStream2(impl.context.get(), &output, &input, operation);
        if (ZSTD_isError(result)) {
            fail_library(RecordV3ErrorCode::BadProfile, "segment compression", result);
        }
        if (result == 0 && input.pos == input.size) {
            break;
        }
        if (output.pos == output.size) {
            impl.output.resize(impl.output.size() * 2);
            output.dst = impl.output.data();
            output.size = impl.output.size();
        }
    }
    // The returned bytes exist before the frame advances, so a failed copy leaves the compressor unable to continue
    // rather than positioned after bytes no caller received.
    std::string stored(impl.output.data(), output.pos);
    impl.broken = false;
    ++impl.next_position;
    impl.frame_ended = last;
    return stored;
}

std::uint64_t FrameCompressor::position() const noexcept { return impl_ ? impl_->next_position : 0; }

bool FrameCompressor::ended() const noexcept { return !impl_ || impl_->frame_ended; }

std::uint32_t FrameCompressor::dictionary_id() const noexcept { return impl_ ? impl_->dictionary : 0; }

CodecSettings FrameCompressor::settings() const noexcept {
    return impl_ ? impl_->settings : CodecSettings{};
}

std::optional<std::uint64_t> FrameCompressor::frame_profile() const noexcept {
    return impl_ ? impl_->frame_profile : std::nullopt;
}

std::uint64_t FrameCompressor::memory_bytes() const {
    if (!impl_) {
        return 0;
    }
    if (impl_->broken) {
        fail(RecordV3ErrorCode::FrameBroken, "the frame's context failed and cannot report its memory");
    }
    const std::size_t size = ZSTD_sizeof_CCtx(impl_->context.get());
    if (ZSTD_isError(size)) {
        fail_library(RecordV3ErrorCode::BadProfile, "context size", size);
    }
    return static_cast<std::uint64_t>(size);
}

bool FrameCompressor::usable() const noexcept { return impl_ && !impl_->broken; }

std::size_t FrameCompressor::compression_call_count() const noexcept {
    return impl_ ? impl_->compression_calls : 0;
}

void FrameCompressor::fail_next_compression() noexcept {
    if (impl_) {
        impl_->fail_next = true;
    }
}

FrameCompressor refeed_frame(const DictionarySet& dictionaries, std::uint32_t dictionary_id,
                             const CodecSettings& settings,
                             std::span<const std::string> committed_raw_bodies) {
    FrameCompressor frame(dictionaries, dictionary_id, settings);
    if (static_cast<std::uint64_t>(committed_raw_bodies.size()) >= settings.restart_frame_k) {
        fail(RecordV3ErrorCode::FrameBroken, "the committed bodies fill the frame, so no position follows them");
    }
    for (std::size_t position = 0; position < committed_raw_bodies.size(); ++position) {
        (void)frame.append(static_cast<std::uint64_t>(position), committed_raw_bodies[position]);
    }
    return frame;
}

ContextCache::ContextCache(std::shared_ptr<const DictionarySet> dictionaries, std::uint64_t budget_bytes)
    : impl_(std::make_unique<Impl>()) {
    if (!dictionaries) {
        fail(RecordV3ErrorCode::BadProfile, "the cache needs a dictionary set");
    }
    impl_->dictionaries = std::move(dictionaries);
    impl_->budget       = budget_bytes;
}

ContextCache::~ContextCache() = default;
ContextCache::ContextCache(ContextCache&& other) noexcept = default;
ContextCache& ContextCache::operator=(ContextCache&& other) noexcept = default;

const DictionarySet& ContextCache::dictionaries() const {
    if (!impl_) {
        fail(RecordV3ErrorCode::FrameBroken, "the cache was moved from and holds no dictionaries");
    }
    return *impl_->dictionaries;
}

std::optional<FrameCompressor> ContextCache::take(const StreamContextKey& key) {
    if (!impl_) {
        return std::nullopt;
    }
    Impl&                       impl = *impl_;
    std::lock_guard<std::mutex> lock(impl.mutex);
    auto                        found = impl.entries.find(key.key);
    if (found == impl.entries.end()) {
        ++impl.misses;
        return std::nullopt;
    }
    if (!(found->second.position == key.position)) {
        impl.bytes -= found->second.memory;
        impl.entries.erase(found);
        ++impl.misses;
        return std::nullopt;
    }
    ++impl.hits;
    impl.bytes -= found->second.memory;
    FrameCompressor context = std::move(found->second.context);
    impl.entries.erase(found);
    return std::move(context);
}

void ContextCache::promote(const StreamContextKey& key, FrameCompressor context) {
    if (!impl_) {
        return;
    }
    Impl& impl = *impl_;
    if (!context.usable() || context.ended() || context.impl_->built_from != impl.dictionaries.get()) {
        std::lock_guard<std::mutex> lock(impl.mutex);
        if (auto found = impl.entries.find(key.key); found != impl.entries.end()) {
            impl.bytes -= found->second.memory;
            impl.entries.erase(found);
        }
        return;
    }
    context.impl_->owner = impl.dictionaries;
    std::string released_output;
    released_output.swap(context.impl_->output);
    const std::uint64_t memory = context.memory_bytes();
    std::lock_guard<std::mutex> lock(impl.mutex);
    if (auto found = impl.entries.find(key.key); found != impl.entries.end()) {
        impl.bytes -= found->second.memory;
        impl.entries.erase(found);
    }
    if (memory > impl.budget) {
        ++impl.evictions;
        return;
    }
    impl.entries.emplace(key.key, Impl::Entry{key.position, std::move(context), memory, ++impl.use_sequence});
    impl.bytes += memory;
    while (impl.bytes > impl.budget && !impl.entries.empty()) {
        impl.evict_one();
    }
}

bool ContextCache::drop(std::string_view stream_key) {
    if (!impl_) {
        return false;
    }
    Impl&                       impl = *impl_;
    std::lock_guard<std::mutex> lock(impl.mutex);
    auto                        found = impl.entries.find(std::string(stream_key));
    if (found == impl.entries.end()) {
        return false;
    }
    impl.bytes -= found->second.memory;
    impl.entries.erase(found);
    return true;
}

void ContextCache::clear() {
    if (!impl_) {
        return;
    }
    Impl&                       impl = *impl_;
    std::lock_guard<std::mutex> lock(impl.mutex);
    impl.entries.clear();
    impl.bytes = 0;
    impl.use_sequence = 0;
}

std::size_t ContextCache::size() const {
    if (!impl_) {
        return 0;
    }
    Impl&                       impl = *impl_;
    std::lock_guard<std::mutex> lock(impl.mutex);
    return impl.entries.size();
}

std::uint64_t ContextCache::bytes() const {
    if (!impl_) {
        return 0;
    }
    Impl&                       impl = *impl_;
    std::lock_guard<std::mutex> lock(impl.mutex);
    return impl.bytes;
}

std::uint64_t ContextCache::budget_bytes() const {
    if (!impl_) {
        return 0;
    }
    Impl&                       impl = *impl_;
    std::lock_guard<std::mutex> lock(impl.mutex);
    return impl.budget;
}

std::size_t ContextCache::hit_count() const {
    if (!impl_) {
        return 0;
    }
    Impl&                       impl = *impl_;
    std::lock_guard<std::mutex> lock(impl.mutex);
    return impl.hits;
}

std::size_t ContextCache::miss_count() const {
    if (!impl_) {
        return 0;
    }
    Impl&                       impl = *impl_;
    std::lock_guard<std::mutex> lock(impl.mutex);
    return impl.misses;
}

std::size_t ContextCache::eviction_count() const {
    if (!impl_) {
        return 0;
    }
    Impl&                       impl = *impl_;
    std::lock_guard<std::mutex> lock(impl.mutex);
    return impl.evictions;
}

struct StreamWriteHandle::Impl {
    ContextCache*                  cache = nullptr;
    std::string                    stream_key;
    std::uint64_t                  sequence = 0;
    std::optional<FrameCompressor> compressor;
    Segment                        segment;
    std::uint64_t                  index_in_frame = 0;
    bool                           frame_ended = false;
    bool                           resolved = false;
};

StreamWriteHandle::StreamWriteHandle(ContextCache& cache, std::string stream_key, std::uint64_t sequence,
                                     FrameCompressor compressor, Segment segment, std::uint64_t index_in_frame,
                                     bool frame_ended)
    : impl_(std::make_unique<Impl>()) {
    impl_->cache          = &cache;
    impl_->stream_key     = std::move(stream_key);
    impl_->sequence       = sequence;
    impl_->compressor     = std::move(compressor);
    impl_->segment        = std::move(segment);
    impl_->index_in_frame = index_in_frame;
    impl_->frame_ended    = frame_ended;
}

StreamWriteHandle::~StreamWriteHandle() = default;
StreamWriteHandle::StreamWriteHandle(StreamWriteHandle&& other) noexcept = default;
StreamWriteHandle& StreamWriteHandle::operator=(StreamWriteHandle&& other) noexcept = default;

const Segment& StreamWriteHandle::segment() const noexcept {
    static const Segment empty;
    return impl_ ? impl_->segment : empty;
}

std::uint64_t StreamWriteHandle::index_in_frame() const noexcept {
    return impl_ ? impl_->index_in_frame : 0;
}

std::uint64_t StreamWriteHandle::sequence() const noexcept { return impl_ ? impl_->sequence : 0; }

bool StreamWriteHandle::has_next_position() const noexcept { return impl_ && !impl_->frame_ended; }

void StreamWriteHandle::promote(const StreamPosition& committed) {
    if (!impl_ || impl_->resolved) {
        return;
    }
    Impl& impl = *impl_;
    // The handle is resolved and its context moved out before anything can throw, so a throw leaves no compressor
    // behind.
    impl.resolved = true;
    std::optional<FrameCompressor> context = std::move(impl.compressor);
    impl.compressor.reset();
    if (committed.committed_sequence != impl.sequence) {
        fail(RecordV3ErrorCode::FrameBroken, "the committed position is not at the sequence of the written segment");
    }
    if (context.has_value()) {
        // An ended context is not kept: the cache replaces the stream's entry with nothing.
        impl.cache->promote(StreamContextKey{impl.stream_key, committed}, std::move(*context));
    }
}

void StreamWriteHandle::drop() {
    if (!impl_ || impl_->resolved) {
        return;
    }
    impl_->compressor.reset();
    impl_->resolved = true;
}

namespace {

/// The restart frame size a profile declares. BadProfile when it declares none or 0.
std::uint64_t restart_frame_k_of(const CodecProfile& profile) {
    if (!profile.restart_frame_k.has_value() || *profile.restart_frame_k == 0) {
        fail(RecordV3ErrorCode::BadProfile, "the profile declares no non-zero restart frame size");
    }
    return *profile.restart_frame_k;
}

/// The settings a frame of the streamed profile is written with: the profile's level, window log and K.
CodecSettings frame_settings_of(const CodecProfile& profile) {
    if (!profile.dictionary_id.has_value() || !profile.window_log.has_value() || !profile.level.has_value()) {
        fail(RecordV3ErrorCode::BadProfile, "streamed profile requires a dictionary, a window and a level");
    }
    const std::uint64_t restart_frame_k = restart_frame_k_of(profile);
    const ZSTD_bounds   level_bounds    = ZSTD_cParam_getBounds(ZSTD_c_compressionLevel);
    check(level_bounds, "compression level bounds");
    if (*profile.level < level_bounds.lowerBound || *profile.level > level_bounds.upperBound) {
        fail(RecordV3ErrorCode::BadProfile, "the profile's compression level is outside the library's bounds");
    }
    const CodecSettings settings{static_cast<int>(*profile.level), *profile.window_log, restart_frame_k};
    validate_codec_settings(settings);
    return settings;
}

}  // namespace

StreamWriteHandle write_streamed_segment(ContextCache& cache, const CodecProfileTable& profiles,
                                         const ContainerRules& rules, std::string_view stream_key,
                                         std::string_view head_id, std::optional<std::uint64_t> committed_sequence,
                                         std::optional<std::uint64_t> committed_index_in_frame,
                                         std::optional<std::uint64_t> committed_profile_id,
                                         std::uint64_t profile_id,
                                         const std::function<std::vector<std::string>()>& committed_raw_bodies,
                                         const std::vector<SegmentEntry>& entries) {
    const std::uint64_t sequence =
        (committed_sequence.has_value() &&
         *committed_sequence != std::numeric_limits<std::uint64_t>::max())
            ? *committed_sequence + std::uint64_t{1}
            : std::uint64_t{0};
    return write_streamed_segment_for_sequence(cache, profiles, rules, stream_key, head_id, sequence,
                                             committed_sequence, committed_index_in_frame, committed_profile_id,
                                             profile_id, committed_raw_bodies, entries);
}

StreamWriteHandle write_streamed_segment_for_sequence(
    ContextCache& cache, const CodecProfileTable& profiles, const ContainerRules& rules,
    std::string_view stream_key, std::string_view head_id, std::uint64_t next_sequence,
    std::optional<std::uint64_t> committed_sequence, std::optional<std::uint64_t> committed_index_in_frame,
    std::optional<std::uint64_t> committed_profile_id, std::uint64_t profile_id,
    const std::function<std::vector<std::string>()>& committed_raw_bodies,
    const std::vector<SegmentEntry>& entries) {
    const CodecProfile& profile = profiles.at(profile_id);
    require_writable_profile(profile, rules);
    if (codec_construction(profile.codec_id, rules) != CodecConstruction::StreamedZstd) {
        fail(RecordV3ErrorCode::CodecUnavailable, "the profile's codec construction is not streamed zstd");
    }
    const CodecSettings frame_settings = frame_settings_of(profile);
    if (*profile.dictionary_id > std::numeric_limits<std::uint32_t>::max()) {
        fail(RecordV3ErrorCode::UnknownProfile, "no dictionary has the id the profile declares");
    }
    if (committed_sequence.has_value() != committed_index_in_frame.has_value() ||
        committed_sequence.has_value() != committed_profile_id.has_value()) {
        fail(RecordV3ErrorCode::FrameBroken,
             "a committed position needs a sequence, an index in the frame and a profile");
    }
    if (committed_sequence.has_value()) {
        if (*committed_sequence == std::numeric_limits<std::uint64_t>::max()) {
            fail(RecordV3ErrorCode::FrameBroken, "the committed sequence has no successor");
        }
        if (next_sequence != *committed_sequence + std::uint64_t{1}) {
            fail(RecordV3ErrorCode::FrameBroken, "next_sequence does not follow committed_sequence");
        }
    }
    std::uint64_t index = 0;
    if (committed_index_in_frame.has_value()) {
        const CodecProfile& committed_profile = profiles.at(*committed_profile_id);
        // A committed segment whose profile has no restart frame (its construction is not the streamed one) leaves no
        // frame open, so the next segment starts a frame. Otherwise the committed segment's profile says where its
        // frame ends, so a frame is continued or ended by its own K whatever the next segment's profile declares.
        if (codec_construction(committed_profile.codec_id, rules) == CodecConstruction::StreamedZstd) {
            const std::uint64_t committed_k = restart_frame_k_of(committed_profile);
            if (*committed_index_in_frame >= committed_k) {
                fail(RecordV3ErrorCode::FrameBroken, "the committed index is not a position of the frame");
            }
            index = next_index_in_frame(*committed_index_in_frame, committed_k, false);
        }
    }
    // A frame has one profile, so its level, window, dictionary and K. Checked before the cache is consulted.
    if (index != 0 && *committed_profile_id != profile_id) {
        fail(RecordV3ErrorCode::FrameBroken, "the open frame was written under another profile");
    }
    const std::uint32_t dictionary_id = static_cast<std::uint32_t>(*profile.dictionary_id);
    const std::shared_ptr<const DictionarySet> dictionaries = CodecAccess::cache_set(cache);

    FrameCompressor frame = [&]() -> FrameCompressor {
        if (index == 0) {
            // A frame start never continues a context, so an entry the stream still has is destroyed.
            (void)cache.drop(stream_key);
            FrameCompressor fresh(*dictionaries, dictionary_id, frame_settings);
            CodecAccess::share_set(fresh, dictionaries);
            return fresh;
        }
        std::optional<FrameCompressor> taken = cache.take(
            StreamContextKey{std::string(stream_key), StreamPosition{*committed_sequence, std::string(head_id)}});
        // A taken context is continued only when it is the context a re-feed builds here: usable, with the profile's
        // dictionary and settings, at the stated position, in a frame of this profile. Any other is destroyed and the
        // call re-feeds, so what is stored and whether the call is refused do not depend on what the cache held. A
        // context the cache kept already shares ownership of the cache's set.
        if (taken.has_value()) {
            const std::optional<std::uint64_t> taken_profile = taken->frame_profile();
            if (taken->usable() && taken->dictionary_id() == dictionary_id && taken->settings() == frame_settings &&
                taken->position() == index && (!taken_profile.has_value() || *taken_profile == profile_id)) {
                CodecAccess::set_frame_profile(*taken, profile_id);
                return std::move(*taken);
            }
        }
        taken.reset();
        std::vector<std::string> bodies = committed_raw_bodies();
        if (static_cast<std::uint64_t>(bodies.size()) != index) {
            fail(RecordV3ErrorCode::FrameBroken,
                 "the committed bodies do not fill the stated position");
        }
        FrameCompressor refed = refeed_frame(*dictionaries, dictionary_id, frame_settings, bodies);
        CodecAccess::set_frame_profile(refed, profile_id);
        CodecAccess::share_set(refed, dictionaries);
        return refed;
    }();

    Segment segment = encode_streamed_segment(frame, profile_id, index, entries, profiles, rules);
    const bool ended = frame.ended();
    return StreamWriteHandle(cache, std::string(stream_key), next_sequence, std::move(frame), std::move(segment), index,
                             ended);
}

std::vector<std::string> read_frame(const DictionarySet& dictionaries, const CodecProfile& profile,
                                    std::uint64_t max_body_bytes,
                                    std::span<const FrameSegmentBytes> segments, std::uint64_t target) {
    if (!profile.dictionary_id.has_value() || !profile.window_log.has_value()) {
        fail(RecordV3ErrorCode::BadProfile, "streamed profile requires both a dictionary and a window");
    }
    const ZSTD_bounds decoder_window_bounds = ZSTD_dParam_getBounds(ZSTD_d_windowLogMax);
    check(decoder_window_bounds, "decoder window log bounds");
    if (*profile.window_log < static_cast<std::uint64_t>(decoder_window_bounds.lowerBound) ||
        *profile.window_log > static_cast<std::uint64_t>(decoder_window_bounds.upperBound)) {
        fail(RecordV3ErrorCode::BadProfile, "the window log is outside the bounds the decoder accepts");
    }
    if (*profile.dictionary_id > std::numeric_limits<std::uint32_t>::max()) {
        fail(RecordV3ErrorCode::UnknownProfile, "no dictionary has the id the profile declares");
    }
    const std::uint32_t dictionary_id = static_cast<std::uint32_t>(*profile.dictionary_id);
    const std::uint64_t window_log    = *profile.window_log;
    const ZSTD_DDict*   dictionary    = dictionaries.decompression_dictionary(dictionary_id);
    if (target >= segments.size()) {
        fail(RecordV3ErrorCode::FrameBroken, "the frame does not supply the segments through the target");
    }

    for (std::size_t i = 0; i <= target; ++i) {
        if (segments[i].index_in_frame != static_cast<std::uint64_t>(i)) {
            fail(RecordV3ErrorCode::FrameBroken,
                 "a segment's position is not its slot, so a position of the frame is missing");
        }
        if (segments[i].raw_length > max_body_bytes) {
            fail(RecordV3ErrorCode::BodyTooLarge, "a stated body length exceeds max_body_bytes");
        }
        if constexpr (sizeof(std::size_t) < sizeof(std::uint64_t)) {
            if (segments[i].raw_length > std::numeric_limits<std::size_t>::max()) {
                fail(RecordV3ErrorCode::BodyTooLarge, "a stated body length exceeds the addressable size");
            }
        }
        // A flush with no input writes no byte and a body with bytes always emits some, so empty stored bytes hold
        // only an empty body. The segment is refused here, before anything is allocated for it.
        if (segments[i].stored.empty() && segments[i].raw_length != 0) {
            fail(RecordV3ErrorCode::BodyLengthMismatch,
                 "a segment with no stored bytes cannot hold the stated length");
        }
    }

    // Leading empty bodies have no bytes, so the frame header sits in the first segment that has some.
    std::size_t first_stored = 0;
    while (first_stored <= target && segments[first_stored].stored.empty()) {
        ++first_stored;
    }
    if (first_stored > target) {
        return std::vector<std::string>(static_cast<std::size_t>(target) + 1);
    }

    std::string      header_bytes;
    std::size_t      supplied = first_stored;
    ZSTD_FrameHeader frame_header{};
    for (;;) {
        const std::size_t header_result =
            ZSTD_getFrameHeader(&frame_header, header_bytes.data(), header_bytes.size());
        if (ZSTD_isError(header_result)) {
            fail_library(RecordV3ErrorCode::CorruptBody, "frame header", header_result);
        }
        if (header_result == 0) {
            break;
        }
        if (supplied > target || header_bytes.size() >= ZSTD_FRAMEHEADERSIZE_MAX) {
            fail(RecordV3ErrorCode::CorruptBody, "the frame header is incomplete");
        }
        const std::size_t      missing = ZSTD_FRAMEHEADERSIZE_MAX - header_bytes.size();
        const std::string_view stored  = segments[supplied].stored;
        header_bytes += stored.substr(0, std::min(missing, stored.size()));
        ++supplied;
    }
    if (frame_header.frameType != ZSTD_frame) {
        fail(RecordV3ErrorCode::CorruptBody, "the stored bytes are not a zstd frame");
    }
    if (frame_header.dictID != dictionary_id) {
        fail(RecordV3ErrorCode::IdMismatch, "the frame names a dictionary id other than the profile's");
    }
    const std::uint64_t window_limit = std::uint64_t{1} << window_log;
    if (frame_header.windowSize > window_limit) {
        fail(RecordV3ErrorCode::BadProfile, "the frame needs a larger window than the profile declares");
    }

    DCtxPtr context(ZSTD_createDCtx());
    if (!context) {
        fail(RecordV3ErrorCode::AllocationFailed, "the library could not create a decompression context");
    }
    const std::size_t window_limit_set =
        ZSTD_DCtx_setParameter(context.get(), ZSTD_d_windowLogMax, static_cast<int>(window_log));
    if (ZSTD_isError(window_limit_set)) {
        fail_library(RecordV3ErrorCode::BadProfile, "decoder window limit", window_limit_set);
    }
    const std::size_t referenced = ZSTD_DCtx_refDDict(context.get(), dictionary);
    if (ZSTD_isError(referenced)) {
        fail_library(RecordV3ErrorCode::BadProfile, "decompression dictionary", referenced);
    }
    const std::size_t reset = ZSTD_DCtx_reset(context.get(), ZSTD_reset_session_only);
    if (ZSTD_isError(reset)) {
        fail_library(RecordV3ErrorCode::BadProfile, "frame start reset", reset);
    }

    std::vector<std::string> bodies;
    bodies.reserve(static_cast<std::size_t>(target) + 1);
    for (std::size_t i = 0; i <= target; ++i) {
        if (segments[i].stored.empty()) {
            // The stated length is 0. No input is fed and the previous call showed nothing held back: nothing is
            // decoded, and the library's no-progress count does not advance.
            bodies.emplace_back();
            continue;
        }
        bodies.emplace_back(static_cast<std::size_t>(segments[i].raw_length), '\0');
        std::string&   body = bodies.back();
        ZSTD_inBuffer  input{segments[i].stored.data(), segments[i].stored.size(), 0};
        char           empty_body_byte = 0;
        ZSTD_outBuffer output{body.empty() ? static_cast<void*>(&empty_body_byte) : static_cast<void*>(body.data()),
                              body.size(), 0};
        bool           frame_ended = false;
        while (input.pos < input.size) {
            const std::size_t result = ZSTD_decompressStream(context.get(), &output, &input);
            check_stored(result, "segment decompression");
            // The frame's end comes first: bytes after it break the frame whatever the stated length. A result of 0
            // means the frame is decoded and flushed, so the body is not longer than stated.
            if (result == 0) {
                if (input.pos < input.size) {
                    fail(RecordV3ErrorCode::FrameBroken, "the frame ends before the last byte of a segment");
                }
                if (i < target) {
                    fail(RecordV3ErrorCode::FrameBroken, "the frame ends at a segment that is not the target");
                }
                frame_ended = true;
            }
            if (output.pos == output.size && input.pos < input.size) {
                fail(RecordV3ErrorCode::BodyLengthMismatch,
                     "a decompressed body is longer than its header states");
            }
        }
        if (output.pos != body.size()) {
            fail(RecordV3ErrorCode::BodyLengthMismatch,
                 "a decompressed body length differs from its header");
        }
        // An empty body emits bytes only as the frame's end, so stored bytes that state a length of 0 hold it.
        if (body.empty() && !frame_ended) {
            fail(RecordV3ErrorCode::BodyLengthMismatch,
                 "a segment that states a length of 0 holds bytes but not the frame's end");
        }
        // The segment's block may have been decoded while only part of it fit the output, with the rest held by
        // the library; a byte flushed from that remainder means the body is longer than its header states.
        char           probe_byte = 0;
        ZSTD_outBuffer probe{&probe_byte, 1, 0};
        ZSTD_inBuffer  no_input{nullptr, 0, 0};
        check_stored(ZSTD_decompressStream(context.get(), &probe, &no_input), "segment flush");
        if (probe.pos != 0) {
            fail(RecordV3ErrorCode::BodyLengthMismatch,
                 "a decompressed body is longer than its header states");
        }
    }
    return bodies;
}

Segment encode_streamed_segment(FrameCompressor& frame, std::uint64_t profile_id,
                                std::uint64_t index_in_frame,
                                const std::vector<SegmentEntry>& entries,
                                const CodecProfileTable& profiles, const ContainerRules& rules) {
    const CodecProfile& profile = profiles.at(profile_id);
    require_writable_profile(profile, rules);
    if (codec_construction(profile.codec_id, rules) != CodecConstruction::StreamedZstd) {
        fail(RecordV3ErrorCode::CodecUnavailable, "the profile's codec construction is not streamed zstd");
    }
    if (!profile.dictionary_id.has_value() || !profile.window_log.has_value() || !profile.level.has_value() ||
        !profile.restart_frame_k.has_value()) {
        fail(RecordV3ErrorCode::BadProfile,
             "streamed profile requires a dictionary, a window, a level and a restart frame size");
    }
    if (*profile.dictionary_id > std::numeric_limits<std::uint32_t>::max()) {
        fail(RecordV3ErrorCode::UnknownProfile, "no dictionary has the id the profile declares");
    }
    const CodecSettings settings = frame.settings();
    if (*profile.dictionary_id != static_cast<std::uint64_t>(frame.dictionary_id()) ||
        *profile.window_log != settings.window_log ||
        *profile.level != static_cast<std::int64_t>(settings.level) ||
        *profile.restart_frame_k != settings.restart_frame_k) {
        fail(RecordV3ErrorCode::BadProfile,
             "the frame compressor is configured other than the profile declares");
    }
    // A frame has one profile: its first segment gives it, and every later segment names it.
    if (index_in_frame != 0) {
        const std::optional<std::uint64_t> frame_profile = frame.frame_profile();
        if (!frame_profile.has_value() || *frame_profile != profile_id) {
            fail(RecordV3ErrorCode::FrameBroken, "the frame was started under another profile");
        }
    }
    std::string body;
    for (const SegmentEntry& entry : entries) {
        append_segment_entry(body, entry, rules);
    }
    if (body.size() > rules.max_body_bytes) {
        fail(RecordV3ErrorCode::BodyTooLarge, "encoded segment body exceeds max_body_bytes");
    }
    // The header bytes exist before the frame advances, so nothing that can fail runs after the append.
    std::string header = encode_segment_header(SegmentHeader{profile_id, index_in_frame, entries.size(), body.size()});
    std::string stored = frame.append(index_in_frame, body);
    if (index_in_frame == 0) {
        CodecAccess::set_frame_profile(frame, profile_id);
    }
    return Segment{std::move(header), std::move(stored)};
}

DecodedSegment decode_streamed_segment(const DictionarySet& dictionaries,
                                       std::span<const Segment> frame_segments, std::uint64_t target,
                                       const CodecProfileTable& profiles, const ContainerRules& rules) {
    if (target >= frame_segments.size()) {
        fail(RecordV3ErrorCode::FrameBroken, "the frame does not supply the segments through the target");
    }
    std::vector<SegmentHeader> headers;
    headers.reserve(static_cast<std::size_t>(target) + 1);
    for (std::size_t i = 0; i <= target; ++i) {
        headers.push_back(decode_segment_header(frame_segments[i].header));
    }
    check_frame_chain(headers);

    const SegmentHeader header = headers[static_cast<std::size_t>(target)];
    for (const SegmentHeader& earlier : headers) {
        if (earlier.profile_id != header.profile_id) {
            fail(RecordV3ErrorCode::BadProfile, "a segment of the frame names a profile other than the target's");
        }
    }
    const CodecProfile& profile = profiles.at(header.profile_id);
    if (!declares_container_version(rules, profile.container_version)) {
        fail(RecordV3ErrorCode::UnknownContainerVersion, "undeclared container version");
    }
    if (codec_construction(profile.codec_id, rules) != CodecConstruction::StreamedZstd) {
        fail(RecordV3ErrorCode::CodecUnavailable, "the profile's codec construction is not streamed zstd");
    }
    if (!profile.dictionary_id.has_value() || !profile.window_log.has_value()) {
        fail(RecordV3ErrorCode::BadProfile, "streamed profile requires both a dictionary and a window");
    }

    std::vector<FrameSegmentBytes> segments;
    segments.reserve(headers.size());
    for (std::size_t i = 0; i < headers.size(); ++i) {
        segments.push_back(
            FrameSegmentBytes{headers[i].body_length, frame_segments[i].body, headers[i].index_in_frame});
    }
    const std::vector<std::string> bodies =
        read_frame(dictionaries, profile, rules.max_body_bytes, segments, target);
    std::vector<SegmentEntry> entries =
        decode_segment_entries(bodies[static_cast<std::size_t>(target)], header.entry_count, rules);
    return DecodedSegment{header, profile, std::move(entries)};
}

}  // namespace neograph::program::detail::record_v3
