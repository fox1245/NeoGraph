// Test-only (not part of the module): a reference store registered with the store bridge, for the conformance suites.
//
// It owns a set of in-memory stores (wasm/memory_stores.h) and the handle that names the JavaScript object wrapping
// them. The JavaScript driver (wasm/test/store_conformance_test.mjs) provides Module.ngTestRegisterStores(set) and
// Module.ngTestReleaseStores(handle).
#pragma once

#include <neograph/program/transition_store.h>

namespace neograph::wasm::testing {

class ReferenceStores {
public:
    /// `with_layout`: the transition store also writes the binary record layout, with the check that compares the two
    /// layouts after every write, for the tests that arm the layout's fault points; `v3`: register a Format v3
    /// reference transition store (`contractVersion: 3`).
    explicit ReferenceStores(bool with_layout = false, bool v3 = false);
    ~ReferenceStores();
    ReferenceStores(const ReferenceStores&)            = delete;
    ReferenceStores& operator=(const ReferenceStores&) = delete;

    /// The handle to give adapt_js_stores.
    int  handle() const noexcept { return handle_; }
    bool is_v3() const noexcept { return v3_; }
    /// The next publication to the transition store fails at `point` (the in-memory store's one-shot fault).
    void fail_next_publication(program::ProgramTransitionFaultPoint point);
    /// Arms or clears a named Format v3 JS host fault point (`WriteStage::*` or `ProgramTransitionFaultPoint` name).
    void arm_v3_fault(std::string_view point);
    void clear_v3_fault();

private:
    int  set_    = 0;
    int  handle_ = 0;
    bool v3_     = false;
};

}  // namespace neograph::wasm::testing
