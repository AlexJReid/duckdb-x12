// The only translation unit that defines the C API function table and the entry point. The name
// must match the file name DuckDB loads: x12.duckdb_extension calls x12_init_c_api.
#define DUCKDB_EXTENSION_NAME x12
// The entry point macro already applies dllexport through DUCKDB_CAPI_ENTRY_VISIBILITY.
#ifdef _WIN32
#define DUCKDB_EXTENSION_API
#endif
#include "duckdb_extension.h"

#include "functions.hpp"

#include <exception>

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_connection connection, duckdb_extension_info info,
                            struct duckdb_extension_access *access)
{
    try {
        duckdb_x12::register_functions(connection);
        return true;
    } catch (const std::exception &e) {
        access->set_error(info, e.what());
    } catch (...) {
        access->set_error(info, "x12: unknown error during load");
    }
    return false;
}
