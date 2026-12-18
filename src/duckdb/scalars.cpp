#include "columns.hpp"
#include "compat.hpp"
#include "functions.hpp"

#include "duckdb/function/function_set.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"

#include <algorithm>
#include <optional>

namespace duckdb_x12
{
using namespace duckdb;
namespace
{

// A parsed document has the same fields as read_x12 except filename.
LogicalType segment_list_type()
{
    child_list_t<LogicalType> fields;
    for (std::size_t i = 1; i < columns.size(); ++i) {
        fields.emplace_back(columns[i].name, column_type(columns[i]));
    }
    return LogicalType::LIST(LogicalType::STRUCT(std::move(fields)));
}

class SegmentListWriter
{
  public:
    explicit SegmentListWriter(Vector &output)
        : list_vector(output), size(ListVector::GetListSize(output)),
          capacity(ListVector::GetListCapacity(output))
    {
        refresh();
    }

    // Envelope indexes restart at one for each document.
    void reset_document() noexcept
    {
        for (auto &field : fields) {
            field.reset_cache();
        }
    }

    list_entry_t append_document(x12::Reader &reader, bool empty_as_null)
    {
        const idx_t start = size;
        while (const auto *segment = reader.next()) {
            if (size == capacity) {
                finish();
                ListVector::Reserve(list_vector, std::max<idx_t>(64, capacity * 2));
                capacity = ListVector::GetListCapacity(list_vector);
                refresh();
            }
            for (auto &field : fields) {
                write_field(field, size, nullptr, reader, *segment, empty_as_null);
            }
            ++size;
        }
        finish();
        return {start, size - start};
    }

  private:
    // Resizing a struct can invalidate all its field buffers.
    void refresh()
    {
        auto &rows = compat::list_child(list_vector);
        for (std::size_t i = 0; i < fields.size(); ++i) {
            fields[i].init(compat::struct_child(rows, i), i + 1);
        }
    }

    void finish()
    {
        for (const auto &field : fields) {
            field.finish();
        }
        ListVector::SetListSize(list_vector, size);
    }

    Vector &list_vector;
    idx_t size;
    idx_t capacity;
    std::array<ColumnWriter, column_count - 1> fields{};
};

void parse(DataChunk &input, ExpressionState &, Vector &output)
{
    UnifiedVectorFormat text_data;
    compat::to_unified_format(input.data[0], input.size(), text_data);
    const auto *texts = UnifiedVectorFormat::GetData<string_t>(text_data);

    UnifiedVectorFormat tolerant_data;
    const bool *tolerant_vals = nullptr;
    if (input.ColumnCount() > 1) {
        compat::to_unified_format(input.data[1], input.size(), tolerant_data);
        tolerant_vals = UnifiedVectorFormat::GetData<bool>(tolerant_data);
    }

    UnifiedVectorFormat nulls_data;
    const bool *nulls_vals = nullptr;
    if (input.ColumnCount() > 2) {
        compat::to_unified_format(input.data[2], input.size(), nulls_data);
        nulls_vals = UnifiedVectorFormat::GetData<bool>(nulls_data);
    }

    compat::set_flat_size(output, input.size());
    auto *entries = compat::flat_data<list_entry_t>(output);
    SegmentListWriter writer(output);
    for (idx_t row = 0; row < input.size(); ++row) {
        const auto text_idx = text_data.sel->get_index(row);
        const auto tol_idx = tolerant_vals ? tolerant_data.sel->get_index(row) : 0;
        const auto null_idx = nulls_vals ? nulls_data.sel->get_index(row) : 0;
        if (!text_data.validity.RowIsValid(text_idx) ||
            (tolerant_vals && !tolerant_data.validity.RowIsValid(tol_idx)) ||
            (nulls_vals && !nulls_data.validity.RowIsValid(null_idx))) {
            entries[row] = {ListVector::GetListSize(output), 0};
            FlatVector::SetNull(output, row, true);
            continue;
        }
        const auto &text = texts[text_idx];
        x12::MemorySource source({text.GetData(), static_cast<std::size_t>(text.GetSize())});
        x12::Options options;
        options.tolerant = tolerant_vals && tolerant_vals[tol_idx];
        const bool nulls = nulls_vals && nulls_vals[null_idx];
        try {
            x12::Reader reader(source, options);
            writer.reset_document();
            entries[row] = writer.append_document(reader, nulls);
        } catch (const x12::Error &error) {
            throw InvalidInputException("x12_parse: %s", error.what());
        }
    }
}

// Search from the 1-based start position. A first match with a NULL value
// takes precedence over any later match.
void pair(DataChunk &input, ExpressionState &, Vector &output)
{
    UnifiedVectorFormat lists_data;
    compat::to_unified_format(input.data[0], input.size(), lists_data);
    const auto *lists = UnifiedVectorFormat::GetData<list_entry_t>(lists_data);

    UnifiedVectorFormat items_data;
    compat::to_unified_format(compat::list_child(input.data[0]),
                              ListVector::GetListSize(input.data[0]), items_data);
    const auto *items = UnifiedVectorFormat::GetData<string_t>(items_data);

    UnifiedVectorFormat starts_data;
    compat::to_unified_format(input.data[1], input.size(), starts_data);
    const auto *starts = UnifiedVectorFormat::GetData<int64_t>(starts_data);

    UnifiedVectorFormat qualifiers_data;
    compat::to_unified_format(input.data[2], input.size(), qualifiers_data);
    const auto *qualifiers = UnifiedVectorFormat::GetData<string_t>(qualifiers_data);

    compat::set_flat_size(output, input.size());
    auto *result = compat::flat_data<string_t>(output);
    for (idx_t row = 0; row < input.size(); ++row) {
        const auto list_idx = lists_data.sel->get_index(row);
        const auto start_idx = starts_data.sel->get_index(row);
        const auto qual_idx = qualifiers_data.sel->get_index(row);
        if (!lists_data.validity.RowIsValid(list_idx) ||
            !starts_data.validity.RowIsValid(start_idx) ||
            !qualifiers_data.validity.RowIsValid(qual_idx) || starts[start_idx] < 1) {
            FlatVector::SetNull(output, row, true);
            continue;
        }
        const auto &list = lists[list_idx];
        const auto start = static_cast<idx_t>(starts[start_idx] - 1);
        const auto &want = qualifiers[qual_idx];
        bool found = false;
        for (idx_t i = start; i + 1 < list.length; i += 2) {
            const auto key_idx = items_data.sel->get_index(list.offset + i);
            if (!items_data.validity.RowIsValid(key_idx) || items[key_idx] != want) {
                continue;
            }
            const auto val_idx = items_data.sel->get_index(list.offset + i + 1);
            if (items_data.validity.RowIsValid(val_idx)) {
                result[row] = StringVector::AddString(output, items[val_idx]);
                found = true;
            }
            break;
        }
        if (!found) {
            FlatVector::SetNull(output, row, true);
        }
    }
}

} // namespace

void register_scalars(ExtensionLoader &loader)
{
    ScalarFunctionSet functions("x12_parse");
    const auto result = segment_list_type();
    for (const auto content : {LogicalType::VARCHAR, LogicalType::BLOB}) {
        for (std::size_t flags = 0; flags <= 2; ++flags) {
            vector<LogicalType> arguments{content};
            arguments.insert(arguments.end(), flags, LogicalType::BOOLEAN);
            ScalarFunction fn("x12_parse", std::move(arguments), result, parse);
            fn.SetFallible();
            functions.AddFunction(std::move(fn));
        }
    }
    CreateScalarFunctionInfo parse_info(std::move(functions));
    FunctionDescription parse_desc;
    parse_desc.description = "Parse an X12 EDI document into a list of segment structs";
    parse_desc.parameter_names = {"content", "tolerant", "empty_as_null"};
    parse_desc.examples = {"x12_parse('ISA*00*...')", "x12_parse(raw_blob, true, true)"};
    parse_desc.categories = {"x12"};
    parse_info.descriptions.push_back(std::move(parse_desc));
    loader.RegisterFunction(std::move(parse_info));

    ScalarFunction lookup(
        "x12_pair",
        {LogicalType::LIST(LogicalType::VARCHAR), LogicalType::BIGINT, LogicalType::VARCHAR},
        LogicalType::VARCHAR, pair);
    CreateScalarFunctionInfo pair_info(std::move(lookup));
    FunctionDescription pair_desc;
    pair_desc.description =
        "Look up a qualifier/value pair in a segment elements list starting at a 1-based index";
    pair_desc.parameter_names = {"elements", "start", "qualifier"};
    pair_desc.examples = {"x12_pair(elements, 1, 'REF')"};
    pair_desc.categories = {"x12"};
    pair_info.descriptions.push_back(std::move(pair_desc));
    loader.RegisterFunction(std::move(pair_info));
}

} // namespace duckdb_x12
