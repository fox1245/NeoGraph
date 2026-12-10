// Host-owned JavaScript callback bridge for WebAssembly graphs and Programs.
//
// Lets JavaScript hosts supply synchronous reducers/conditions and synchronous or
// Promise-returning custom nodes, tools, tool gates, and lifecycle hooks without
// blocking Asio's HostLoop thread.
#pragma once

#include <neograph/graph/loader.h>
#include <neograph/graph/node.h>
#include <neograph/graph/types.h>
#include <neograph/hook_runtime.h>
#include <neograph/json.h>
#include <neograph/tool.h>
#include <neograph/tool_dispatch.h>

#include <memory>
#include <string>

namespace neograph::wasm {

/// Holds a lease on the JS callback bundle handle until dropped, calling Module.ngCbRelease(bundle).
std::shared_ptr<const void> make_callback_bundle_lease(int bundle_handle);

/// Synchronous JS reducer callback (`(current, incoming) => next`). Rejects Promises.
graph::ReducerFn make_js_reducer(int bundle_handle, std::string name, std::shared_ptr<const void> lease);

/// Synchronous JS conditional edge callback (`(state) => branch`). Rejects Promises.
graph::ConditionFn make_js_condition(int bundle_handle, std::string name, std::shared_ptr<const void> lease);

/// NodeFactoryFn wrapping a sync or Promise-returning JS custom node (`(input) => result`).
graph::NodeFactoryFn make_js_node_factory(int bundle_handle, std::string node_type, std::shared_ptr<const void> lease);

/// AsyncTool wrapping a sync or Promise-returning JS tool (`(args, context) => result`).
std::shared_ptr<AsyncTool> make_js_tool(int bundle_handle, const json& spec, std::shared_ptr<const void> lease);

/// Graph ToolGate wrapping a sync or Promise-returning JS tool gate (`(call, context) => decision`).
ToolGate make_js_tool_gate(int bundle_handle, std::shared_ptr<const void> lease);

/// HookRuntime backed by InMemoryHookJournal and JS lifecycle callbacks (`{ id, phase, target, ... }`).
std::shared_ptr<HookRuntime> make_js_hook_runtime(int bundle_handle, const json& hooks_spec,
                                                  std::shared_ptr<const void> lease);

}  // namespace neograph::wasm
