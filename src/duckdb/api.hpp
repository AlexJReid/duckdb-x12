#pragma once

// RAII over the DuckDB C extension API. Every handle the API asks us to destroy is owned by a
// std::unique_ptr with a deleter that calls the matching duckdb_destroy_*, so nothing leaks when
// an exception unwinds through glue code. Exceptions never cross back into DuckDB: see guard().

#include "duckdb_extension.h"

#include <exception>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

DUCKDB_EXTENSION_EXTERN

namespace duckdb_x12::api {

// The destroy functions are entries in the API struct, not link-time symbols, so each deleter
// calls through the macro at run time.
#define DUCKDB_X12_HANDLE(Name, Handle, destroy)                                                   \
    struct Name##Deleter {                                                                         \
        void operator()(Handle handle) const noexcept { destroy(&handle); }                       \
    };                                                                                             \
    using Name = std::unique_ptr<std::remove_pointer_t<Handle>, Name##Deleter>;

DUCKDB_X12_HANDLE(LogicalType, duckdb_logical_type, duckdb_destroy_logical_type)
DUCKDB_X12_HANDLE(Value, duckdb_value, duckdb_destroy_value)
DUCKDB_X12_HANDLE(TableFunction, duckdb_table_function, duckdb_destroy_table_function)
DUCKDB_X12_HANDLE(ScalarFunction, duckdb_scalar_function, duckdb_destroy_scalar_function)
DUCKDB_X12_HANDLE(ScalarFunctionSet, duckdb_scalar_function_set, duckdb_destroy_scalar_function_set)
DUCKDB_X12_HANDLE(ClientContext, duckdb_client_context, duckdb_destroy_client_context)
DUCKDB_X12_HANDLE(FileSystem, duckdb_file_system, duckdb_destroy_file_system)
DUCKDB_X12_HANDLE(FileOpenOptions, duckdb_file_open_options, duckdb_destroy_file_open_options)
DUCKDB_X12_HANDLE(FileHandle, duckdb_file_handle, duckdb_destroy_file_handle)
DUCKDB_X12_HANDLE(ErrorData, duckdb_error_data, duckdb_destroy_error_data)

#undef DUCKDB_X12_HANDLE

struct FreeDeleter {
    void operator()(char *text) const noexcept { duckdb_free(text); }
};
using String = std::unique_ptr<char, FreeDeleter>;

inline LogicalType logical_type(duckdb_type type)
{
    return LogicalType(duckdb_create_logical_type(type));
}

inline LogicalType list_of(duckdb_type type)
{
    return LogicalType(duckdb_create_list_type(logical_type(type).get()));
}

inline std::string to_string(duckdb_value value)
{
    const String text(duckdb_get_varchar(value));
    return text ? std::string(text.get()) : std::string();
}

inline std::string error_message(ErrorData error, std::string_view fallback)
{
    if (error && duckdb_error_data_has_error(error.get())) {
        return duckdb_error_data_message(error.get());
    }
    return std::string(fallback);
}

// Reads a file through DuckDB's virtual file system, so local paths, /dev/stdin, and any
// protocol a loaded extension registers (httpfs: s3://, https://; azure: az://) all work.
class File {
public:
    File(duckdb_file_system fs, const std::string &path)
    {
        const FileOpenOptions options(duckdb_create_file_open_options());
        duckdb_file_open_options_set_flag(options.get(), DUCKDB_FILE_FLAG_READ, true);
        duckdb_file_handle handle = nullptr;
        if (duckdb_file_system_open(fs, path.c_str(), options.get(), &handle) == DuckDBError) {
            const FileHandle failed(handle);
            throw std::runtime_error(
                error_message(ErrorData(duckdb_file_system_error_data(fs)), "cannot open file"));
        }
        handle_.reset(handle);
    }

    std::size_t read(std::span<char> out)
    {
        const auto n = duckdb_file_handle_read(handle_.get(), out.data(),
                                               static_cast<int64_t>(out.size()));
        if (n < 0) {
            throw std::runtime_error(error_message(
                ErrorData(duckdb_file_handle_error_data(handle_.get())), "read failed"));
        }
        return static_cast<std::size_t>(n);
    }

private:
    FileHandle handle_;
};

// Runs `body`, turning any exception into a DuckDB error through `set_error`. Every callback
// DuckDB invokes goes through this: an exception must never unwind into DuckDB's C frames.
template <typename Info, typename Body>
void guard(Info info, void (*set_error)(Info, const char *), Body &&body) noexcept
{
    try {
        std::forward<Body>(body)();
    } catch (const std::exception &e) {
        set_error(info, e.what());
    } catch (...) {
        set_error(info, "unknown error");
    }
}

// Hands ownership of a C++ object to DuckDB, which calls back to delete it.
template <typename T> void destroy(void *data) noexcept { delete static_cast<T *>(data); }

} // namespace duckdb_x12::api
