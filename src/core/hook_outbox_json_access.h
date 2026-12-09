#pragma once

#include <neograph/api.h>
#include <neograph/hook_outbox.h>

namespace neograph::detail {

class HookExecutionReceiptAccess {
public:
    static NEOGRAPH_API HookExecutionReceipt parse_json(const json& value);
};

class HookOutboxEntryAccess {
public:
    static NEOGRAPH_API HookOutboxEntry parse_json(const json& value);
};

}  // namespace neograph::detail
