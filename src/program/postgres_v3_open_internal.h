#pragma once

#include "postgres_v3_source.h"

namespace neograph::program::detail::postgres_v3 {

struct OlderFormatOpenInspection {
    std::optional<BootstrapV3Result> v3_bootstrap;
    bool                             legacy_v2_complete          = false;
    bool                             v2_v3_stream_guard_complete = false;
};

NEOGRAPH_PROGRAM_API OlderFormatOpenInspection inspect_open_schema_for_older_format(
    PGconn*                         connection,
    const record_v3::Configuration& configuration = record_v3::schema_data().configuration,
    bool                            use_pipeline  = true);

NEOGRAPH_PROGRAM_API detail::PgWireCounters run_legacy_v2_existing_open_sequence(PGconn* connection);

}  // namespace neograph::program::detail::postgres_v3
