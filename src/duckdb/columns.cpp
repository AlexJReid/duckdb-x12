#include "columns.hpp"
#include "x12/text.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"

#include <algorithm>

namespace duckdb_x12
{
using namespace duckdb;

LogicalType column_type(const ColumnDef &column)
{
    const LogicalType type(column.type);
    return column.list ? LogicalType::LIST(type) : type;
}

void ColumnWriter::init(Vector &output, idx_t index)
{
    column = index;
    vector = &output;
    data = FlatVector::GetDataMutable(output);
    reset_cache();
    child = nullptr;
    if (column < column_count && columns[static_cast<std::size_t>(column)].list) {
        child = &ListVector::GetChildMutable(output);
        size = child->size();
        capacity = FlatVector::GetCapacity(*child);
        child_data = FlatVector::GetDataMutable<string_t>(*child);
    }
}

void ColumnWriter::reset_cache() noexcept
{
    cached_key = std::numeric_limits<std::uint64_t>::max();
}

namespace
{

// The reader already guarantees valid UTF-8 for segment tags and elements.
string_t store_text(Vector &output, std::string_view text)
{
    if (text.size() <= string_t::INLINE_LENGTH) {
        return string_t(text.data(), static_cast<uint32_t>(text.size()));
    }
    return StringVector::AddStringOrBlob(output, text.data(), text.size());
}

// Envelope fields retain the raw bytes. Check UTF-8 once per envelope and map invalid text to NULL.
void write_cached_text(ColumnWriter &col, idx_t row, std::uint64_t key, std::string_view text)
{
    if (col.cached_key != key) {
        col.cached_key = key;
        col.cached_null = text.empty() || !x12::is_utf8(text);
        if (!col.cached_null) {
            col.cached_str = store_text(*col.vector, text);
        }
    }
    if (col.cached_null) {
        FlatVector::SetNull(*col.vector, row, true);
    } else {
        static_cast<string_t *>(col.data)[row] = col.cached_str;
    }
}

void write_index(ColumnWriter &col, idx_t row, std::uint64_t value)
{
    if (value == 0) {
        FlatVector::SetNull(*col.vector, row, true);
        return;
    }
    static_cast<std::uint64_t *>(col.data)[row] = value;
}

void write_cached_char(ColumnWriter &col, idx_t row, std::uint64_t key, char value)
{
    write_cached_text(col, row, key,
                      value == '\0' ? std::string_view{} : std::string_view(&value, 1));
}

} // namespace

void ColumnWriter::append(idx_t row, const std::vector<std::string_view> &items, bool empty_as_null)
{
    const idx_t end = size + items.size();
    if (end > capacity) {
        FlatVector::SetSize(*child, size);
        child->Reserve(std::max(capacity * 2, end));
        capacity = FlatVector::GetCapacity(*child);
        child_data = FlatVector::GetDataMutable<string_t>(*child);
    }
    static_cast<list_entry_t *>(data)[row] = {size, items.size()};
    for (const auto item : items) {
        if (empty_as_null && item.empty()) {
            FlatVector::SetNull(*child, size, true);
        } else {
            child_data[size] = store_text(*child, item);
        }
        ++size;
    }
}

void ColumnWriter::finish() const
{
    if (child) {
        FlatVector::SetSize(*child, size);
    }
}

// Writes one column of one segment. `path` is null for in-memory input.
void write_field(ColumnWriter &col, idx_t row, const std::string *path, const x12::Reader &reader,
                 const x12::Segment &segment, bool empty_as_null)
{
    const x12::Envelope &env = reader.envelope();
    const x12::Delimiters &delimiters = reader.delimiters();
    switch (col.column) {
    case filename:
        write_cached_text(col, row, 0, path ? std::string_view(*path) : std::string_view{});
        break;
    case interchange_index:
        write_index(col, row, env.interchange_index);
        break;
    case sender_id:
        write_cached_text(col, row, env.interchange_index, env.isa06);
        break;
    case receiver_id:
        write_cached_text(col, row, env.interchange_index, env.isa08);
        break;
    case interchange_control:
        write_cached_text(col, row, env.interchange_index, env.isa13);
        break;
    case group_index:
        write_index(col, row, env.group_index);
        break;
    case functional_id:
        write_cached_text(col, row, env.group_index, env.gs01);
        break;
    case application_sender:
        write_cached_text(col, row, env.group_index, env.gs02);
        break;
    case application_receiver:
        write_cached_text(col, row, env.group_index, env.gs03);
        break;
    case group_control:
        write_cached_text(col, row, env.group_index, env.gs06);
        break;
    case version:
        write_cached_text(col, row, env.group_index, env.gs08);
        break;
    case transaction_index:
        write_index(col, row, env.transaction_index);
        break;
    case transaction_type:
        write_cached_text(col, row, env.transaction_index, env.st01);
        break;
    case transaction_control:
        write_cached_text(col, row, env.transaction_index, env.st02);
        break;
    case segment_index:
        write_index(col, row, segment.segment_index);
        break;
    case byte_offset:
        static_cast<std::uint64_t *>(col.data)[row] = segment.byte_offset;
        break;
    case tag:
        static_cast<string_t *>(col.data)[row] = store_text(*col.vector, segment.tag);
        break;
    case elements:
        col.append(row, segment.elements, empty_as_null);
        break;
    case component_separator:
        write_cached_char(col, row, env.interchange_index, delimiters.component);
        break;
    case repetition_separator:
        write_cached_char(col, row, env.interchange_index, delimiters.repetition);
        break;
    case warnings:
        col.append(row, segment.warnings, false);
        break;
    default: // A virtual column such as rowid, which we do not provide.
        FlatVector::SetNull(*col.vector, row, true);
        break;
    }
}

} // namespace duckdb_x12
