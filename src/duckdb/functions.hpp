#pragma once

#include "duckdb_extension.h"

namespace duckdb_x12 {

// Registers read_x12(path | [paths]), x12_parse(content [, tolerant [, empty_as_null]]),
// and x12_pair(elements, start_idx, qualifier). Throws on failure.
void register_functions(duckdb_connection connection);

} // namespace duckdb_x12
