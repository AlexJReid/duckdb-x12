#pragma once

#include "x12/reader.hpp"
#include "duckdb/common/types/vector.hpp"

#include <array>
#include <limits>

namespace duckdb_x12
{

// One row per segment. The envelope columns repeat on every row so a query can filter or group
// by them without a self-join; projection pushdown means unused ones cost nothing.
enum Column : duckdb::idx_t {
    filename,
    interchange_index,
    sender_id,
    receiver_id,
    interchange_control,
    group_index,
    functional_id,
    application_sender,
    application_receiver,
    group_control,
    version,
    transaction_index,
    transaction_type,
    transaction_control,
    segment_index,
    byte_offset,
    tag,
    elements,
    component_separator,
    repetition_separator,
    warnings,
    column_count,
};

struct ColumnDef {
    const char *name;
    duckdb::LogicalTypeId type;
    bool list = false;
};

inline constexpr std::array<ColumnDef, column_count> columns = {{
    {"filename", duckdb::LogicalTypeId::VARCHAR},
    {"interchange_index", duckdb::LogicalTypeId::UBIGINT},
    {"sender_id", duckdb::LogicalTypeId::VARCHAR},
    {"receiver_id", duckdb::LogicalTypeId::VARCHAR},
    {"interchange_control", duckdb::LogicalTypeId::VARCHAR},
    {"group_index", duckdb::LogicalTypeId::UBIGINT},
    {"functional_id", duckdb::LogicalTypeId::VARCHAR},
    {"application_sender", duckdb::LogicalTypeId::VARCHAR},
    {"application_receiver", duckdb::LogicalTypeId::VARCHAR},
    {"group_control", duckdb::LogicalTypeId::VARCHAR},
    {"version", duckdb::LogicalTypeId::VARCHAR},
    {"transaction_index", duckdb::LogicalTypeId::UBIGINT},
    {"transaction_type", duckdb::LogicalTypeId::VARCHAR},
    {"transaction_control", duckdb::LogicalTypeId::VARCHAR},
    {"segment_index", duckdb::LogicalTypeId::UBIGINT},
    {"byte_offset", duckdb::LogicalTypeId::UBIGINT},
    {"tag", duckdb::LogicalTypeId::VARCHAR},
    {"elements", duckdb::LogicalTypeId::VARCHAR, true},
    {"component_separator", duckdb::LogicalTypeId::VARCHAR},
    {"repetition_separator", duckdb::LogicalTypeId::VARCHAR},
    {"warnings", duckdb::LogicalTypeId::VARCHAR, true},
}};

duckdb::LogicalType column_type(const ColumnDef &column);

// Reinitialize when the input document changes or the backing vector grows.
struct ColumnWriter {
    duckdb::idx_t column = 0;
    duckdb::Vector *vector = nullptr;
    void *data = nullptr;
    std::uint64_t cached_key = std::numeric_limits<std::uint64_t>::max();
    duckdb::string_t cached_str{};
    bool cached_null = false;

    void init(duckdb::Vector &output, duckdb::idx_t index);
    void reset_cache() noexcept;
    void append(duckdb::idx_t row, const std::vector<std::string_view> &items, bool empty_as_null);
    void finish() const;

  private:
    duckdb::Vector *child = nullptr;
    duckdb::string_t *child_data = nullptr;
    duckdb::idx_t size = 0;
    duckdb::idx_t capacity = 0;
};

void write_field(ColumnWriter &col, duckdb::idx_t row, const std::string *path,
                 const x12::Reader &reader, const x12::Segment &segment, bool empty_as_null);

} // namespace duckdb_x12
