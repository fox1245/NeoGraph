#pragma once

#include <neograph/api.h>
#include <neograph/runtime_context.h>

#include <vector>

namespace neograph::detail {

class ContextArtifactAccess {
public:
    static NEOGRAPH_API ContextArtifact parse_json(const json& value);
};

class ContextEpochAccess {
public:
    static NEOGRAPH_API ContextEpoch parse_json(const json& value);
};

class ContextAssemblyReceiptAccess {
public:
    static NEOGRAPH_API ContextAssemblyReceipt parse_json(const json&                    value,
                                                          const ContextEpoch&            epoch,
                                                          const std::vector<ContextArtifact>& artifacts);
};

}  // namespace neograph::detail
