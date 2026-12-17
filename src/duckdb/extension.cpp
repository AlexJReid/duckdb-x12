#define DUCKDB_EXTENSION_MAIN
#include "x12_extension.hpp"
#include "functions.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb
{

void X12Extension::Load(ExtensionLoader &loader)
{
    duckdb_x12::register_read_x12(loader);
    duckdb_x12::register_scalars(loader);
}

std::string X12Extension::Name() { return "x12"; }

std::string X12Extension::Version() const
{
#ifdef EXT_VERSION_X12
    return EXT_VERSION_X12;
#else
    return "";
#endif
}

} // namespace duckdb

extern "C" {
DUCKDB_CPP_EXTENSION_ENTRY(x12, loader) { duckdb::X12Extension().Load(loader); }
}
