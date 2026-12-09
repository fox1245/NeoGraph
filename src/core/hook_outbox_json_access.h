#pragma once

#include <neograph/hook_outbox.h>

namespace neograph::detail {

class HookExecutionReceiptAccess {
public:
    static HookExecutionReceipt parse_json(const json& value);
};

class HookOutboxEntryAccess {
public:
    static HookOutboxEntry parse_json(const json& value);
};

}  // namespace neograph::detail
