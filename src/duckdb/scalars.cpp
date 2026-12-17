#include "columns.hpp"
#include "functions.hpp"

#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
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
        : rows(ListVector::GetChildMutable(output)), size(rows.size()),
          capacity(FlatVector::GetCapacity(rows))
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
                rows.Reserve(std::max<idx_t>(64, capacity * 2));
                capacity = FlatVector::GetCapacity(rows);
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
        auto &children = StructVector::GetEntries(rows);
        for (std::size_t i = 0; i < fields.size(); ++i) {
            fields[i].init(children[i], i + 1);
        }
    }

    void finish()
    {
        for (const auto &field : fields) {
            field.finish();
        }
        FlatVector::SetSize(rows, size);
    }

    Vector &rows;
    idx_t size;
    idx_t capacity;
    std::array<ColumnWriter, column_count - 1> fields{};
};

void parse(DataChunk &input, ExpressionState &, Vector &output)
{
    const auto texts = input.data[0].Values<string_t>();
    std::optional<VectorIterator<bool>> tolerant;
    std::optional<VectorIterator<bool>> empty_as_null;
    if (input.ColumnCount() > 1) {
        tolerant.emplace(input.data[1]);
    }
    if (input.ColumnCount() > 2) {
        empty_as_null.emplace(input.data[2]);
    }

    FlatVector::SetSize(output, input.size());
    auto *entries = FlatVector::GetDataMutable<list_entry_t>(output);
    SegmentListWriter writer(output);
    for (idx_t row = 0; row < input.size(); ++row) {
        if (!texts[row].IsValid() || (tolerant && !(*tolerant)[row].IsValid()) ||
            (empty_as_null && !(*empty_as_null)[row].IsValid())) {
            entries[row] = {ListVector::GetListSize(output), 0};
            FlatVector::SetNull(output, row, true);
            continue;
        }
        const auto &text = texts[row].GetValue();
        x12::MemorySource source({text.GetData(), static_cast<std::size_t>(text.GetSize())});
        x12::Options options;
        options.tolerant = tolerant && (*tolerant)[row].GetValue();
        const bool nulls = empty_as_null && (*empty_as_null)[row].GetValue();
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
    const auto lists = input.data[0].Values<list_entry_t>();
    const auto items = ListVector::GetChild(input.data[0]).Values<string_t>();
    const auto starts = input.data[1].Values<int64_t>();
    const auto qualifiers = input.data[2].Values<string_t>();
    FlatVector::SetSize(output, input.size());
    auto *result = FlatVector::GetDataMutable<string_t>(output);
    for (idx_t row = 0; row < input.size(); ++row) {
        if (!lists[row].IsValid() || !starts[row].IsValid() || !qualifiers[row].IsValid() ||
            starts[row].GetValue() < 1) {
            FlatVector::SetNull(output, row, true);
            continue;
        }
        const auto &list = lists[row].GetValue();
        const auto start = static_cast<idx_t>(starts[row].GetValue() - 1);
        const auto &want = qualifiers[row].GetValue();
        bool found = false;
        for (idx_t i = start; i + 1 < list.length; i += 2) {
            const auto key = items[list.offset + i];
            if (!key.IsValid() || key.GetValue() != want) {
                continue;
            }
            const auto value = items[list.offset + i + 1];
            if (value.IsValid()) {
                result[row] = StringVector::AddString(output, value.GetValue());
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
            functions.AddFunction(ScalarFunction("x12_parse", std::move(arguments), result, parse));
        }
    }
    functions.SetFallible();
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
