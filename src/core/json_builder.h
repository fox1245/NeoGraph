// Internal: builds one JSON value inside an arena before materializing into neojson::json (#478).
//
// make() has one overload for each converting constructor of json, with the same
// parameter types, so overload resolution picks the same conversion and a
// member gets the JSON numeric/string type json(argument) gives it.
#pragma once

#include "json_tree.h"

#include <neograph/api.h>
#include <neograph/json.h>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neograph::detail {

struct JsonBuilderNode;
struct JsonBuilderChunk;
struct BorrowedImmHold;

class NEOGRAPH_API JsonBuilder {
public:
    using Value  = JsonBuilderNode*;
    using Member = std::pair<std::string_view, Value>;

    JsonBuilder();
    ~JsonBuilder();
    JsonBuilder(const JsonBuilder&)            = delete;
    JsonBuilder& operator=(const JsonBuilder&) = delete;

    // The converting constructors of json, one for one.
    Value make(std::nullptr_t);
    Value make(bool value);
    Value make(int value);
    Value make(unsigned value);
    Value make(long value);
    Value make(unsigned long value);
    Value make(long long value);
    Value make(unsigned long long value);
    Value make(double value);
    Value make(float value);
    Value make(const char* value);
    Value make(const std::string& value);
    Value make(std::string_view value);
    Value make(const std::vector<std::string>& value);
    // A deep copy / COW share of an existing value.
    Value make(const json& value);
    // A copy of a value read through json_tree.h; a node without a value is copied as null.
    Value copy(JsonNode value);

    Value null() { return make(nullptr); }

    // Members are added in order, replacing any prior matching key on materialization if needed.
    Value object(std::initializer_list<Member> members = {});
    Value array(std::initializer_list<Value> items = {});
    void  push(Value array, Value item);
    void  add(Value object, Value name, Value value);
    void  add(Value object, std::string_view name, Value value);
    // Replaces a present member or appends it, as `object[key] = value` does.
    void  set(Value object, std::string_view key, Value value);

    // The finished json value with `root` as its root. The builder is spent afterwards.
    json finish(Value root) &&;

private:
    void*            alloc_bytes(std::size_t size, std::size_t align);
    std::string_view copy_string(std::string_view text);
    Value            alloc_leaf();

    JsonBuilderChunk* chunks_head_   = nullptr;
    JsonBuilderNode*  nodes_head_    = nullptr;
    BorrowedImmHold*  borrowed_head_ = nullptr;
    bool              has_raw_       = false;
    bool              all_native_    = true;
};

}  // namespace neograph::detail
