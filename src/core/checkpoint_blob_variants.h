#pragma once

// Internal; not installed. The second value of a channel, for a store that keeps channel values
// apart from the checkpoint row.
//
// A store keys a channel value by (thread, channel, version), so that a value that does not change is
// stored once. A thread can hold two values at one key: a second line of history counts the versions
// of its channels from the checkpoint it continues, and reaches a number that the first line used. The
// first value stays at the key, which is its base address. A value that is not the same value gets the
// address (thread, channel, version, id), where id is derived from the exact text its row stores, and
// the checkpoint row names it: the shape of the row is then the second schema string, with a fifth
// member `blob_variants` that maps a channel to the id. A checkpoint without such a value is stored as
// before, with the first schema string and four members.
//
// Two values are the same when their stored texts are the same bytes, or when the values are equal
// under checkpoint_blob_values_equal: an ordered, typed comparison in which the kind of a number, the
// sign of a zero, the order of members and repeated names are differences. Two values that are not the
// same have different texts, so they never share an id. The id is an opaque string to the shape and to
// the readers; the writers make it with an algorithm tag.

#include <neograph/api.h>
#include <neograph/graph/checkpoint.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>

namespace neograph::graph::detail {

inline constexpr const char* kCheckpointStateShapeV1 = "neograph.checkpoint-state-shape/v1";
inline constexpr const char* kCheckpointStateShapeV2 = "neograph.checkpoint-state-shape/v2";

// The second values a stored shape names, as channel -> id; empty for the first schema. Throws what
// restore_checkpoint_storage_shape throws for a shape that this build does not read.
NEOGRAPH_API std::map<std::string, std::string> checkpoint_shape_blob_variants(const json& shape);

// checkpoint_storage_shape(checkpoint), as the second schema when `variants` names any channel.
NEOGRAPH_API json checkpoint_storage_shape_with_variants(
    const Checkpoint& checkpoint, const std::map<std::string, std::string>& variants);

// The id of a value that is stored beside another at one (thread, channel, version): `sha256:` and 64
// lower-case hexadecimal digits, the identity of the exact text the row of the value stores (no version,
// thread or checkpoint). Any text has one.
NEOGRAPH_API std::string checkpoint_blob_variant_id(std::string_view stored_text);

// The levels of nesting checkpoint_blob_values_equal walks with frames in its own stack: a value nested no
// deeper is compared without an allocation, a deeper one with the frames below this depth in a vector. A save
// of the in-memory store compares every channel it keeps unchanged, and with all its frames on the heap each
// comparison of two containers allocated (three times for the values the in-memory cost test saves: an encoded
// message, an object that holds its parts, which hold objects, three levels). Sixteen levels keep values a node
// nests deeper than that in the function too, at the cost of sixteen frames of stack (each two iterators).
inline constexpr std::size_t kCheckpointBlobCompareInlineFrames = 16;

// Whether two channel values are the same value: null as null; booleans by value; numbers by kind and
// exact value (an integer and a real are other values even when the number is equal; two integers are the
// same when their value is, whatever their signedness; two reals when their bits are, so 0.0 and -0.0
// differ); strings by their bytes; arrays element by element in order; objects member by member in
// order, by name and value, repeated names included. It walks the values without recursion and allocates
// nothing but the frames of its walk below kCheckpointBlobCompareInlineFrames levels, so it compares values
// of any depth, size and text encoding, and it throws nothing but std::bad_alloc. When `walked` is given it is increased by the number of value pairs the
// walk looked at.
NEOGRAPH_API bool checkpoint_blob_values_equal_nodes(neograph::detail::JsonNode left,
                                                     neograph::detail::JsonNode right,
                                                     std::uint64_t* walked = nullptr);

NEOGRAPH_API bool checkpoint_blob_values_equal(const json& left, const json& right,
                                               std::uint64_t* walked = nullptr);

// Whether a candidate `channel_values` snapshot matches a checkpoint's native custody projection.
// The three checkpoint wrapper object levels (`channel_values` root, `channels` map, and each
// `channels[name]` entry) match unordered with unique member names so store envelope serialization order
// (`{"version", "value"}` vs `{"value", "version"}`, trailing `"channels"`) does not reject genuine
// checkpoints, while every channel value, channel attribute, and non-`"channels"` root field is
// compared with `checkpoint_blob_values_equal_nodes`.
NEOGRAPH_API bool checkpoint_custody_projections_equal(const json& custody, const json& candidate);

// Test access to an in-memory store (tests only; the installed header names it as a friend and nothing more).
struct NEOGRAPH_API InMemoryCheckpointStoreTestAccess {
    // Forgets every value the store keeps beside the first value of its key, as a store that lost them would.
    static void erase_other_values(InMemoryCheckpointStore& store);
};

} // namespace neograph::graph::detail
