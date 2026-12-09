#pragma once

#include <chrono>

namespace neograph {

/// The bound NeoGraph gives a wait on a PostgreSQL server when the connection string sets no positive connect_timeout:
/// the deadline of a checkpoint store's asynchronous connection attempt, and the bound of a Program transition store's
/// wait for the owner scope's lock after a lost COMMIT answer.
inline constexpr std::chrono::seconds kPostgresDefaultWaitBound{30};

}  // namespace neograph
