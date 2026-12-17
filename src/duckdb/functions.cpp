#include "functions.hpp"

#include "api.hpp"
#include "x12/reader.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace duckdb_x12 {
namespace {

// One row per segment. The envelope columns repeat on every row so a query can filter or group
// by them without a self-join; projection pushdown means unused ones cost nothing.
enum Column : idx_t {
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
    duckdb_type type;
    bool list = false;
};

constexpr std::array<ColumnDef, column_count> columns = {{
    {"filename", DUCKDB_TYPE_VARCHAR},
    {"interchange_index", DUCKDB_TYPE_UBIGINT},
    {"sender_id", DUCKDB_TYPE_VARCHAR},
    {"receiver_id", DUCKDB_TYPE_VARCHAR},
    {"interchange_control", DUCKDB_TYPE_VARCHAR},
    {"group_index", DUCKDB_TYPE_UBIGINT},
    {"functional_id", DUCKDB_TYPE_VARCHAR},
    {"application_sender", DUCKDB_TYPE_VARCHAR},
    {"application_receiver", DUCKDB_TYPE_VARCHAR},
    {"group_control", DUCKDB_TYPE_VARCHAR},
    {"version", DUCKDB_TYPE_VARCHAR},
    {"transaction_index", DUCKDB_TYPE_UBIGINT},
    {"transaction_type", DUCKDB_TYPE_VARCHAR},
    {"transaction_control", DUCKDB_TYPE_VARCHAR},
    {"segment_index", DUCKDB_TYPE_UBIGINT},
    {"byte_offset", DUCKDB_TYPE_UBIGINT},
    {"tag", DUCKDB_TYPE_VARCHAR},
    {"elements", DUCKDB_TYPE_VARCHAR, true},
    {"component_separator", DUCKDB_TYPE_VARCHAR},
    {"repetition_separator", DUCKDB_TYPE_VARCHAR},
    {"warnings", DUCKDB_TYPE_VARCHAR, true},
}};

struct BindData {
    std::vector<std::string> paths;
    x12::Options options;
    bool empty_as_null = false;
    api::ClientContext context;
};

struct GlobalState {
    std::vector<idx_t> projected;
    std::atomic<std::size_t> next_input{0};
};

class FileSource final : public x12::ByteSource {
public:
    FileSource(duckdb_file_system fs, const std::string &path) : file_(fs, path) {}
    std::size_t read(std::span<char> out) override { return file_.read(out); }

private:
    api::File file_;
};

// Each scan thread reads whole inputs, one at a time, with its own FileSystem handle so
// concurrent opens do not race on duckdb_file_system's per-instance error state.
struct ColumnWriter;

// ---------------------------------------------------------------------------------------------
// Output

constexpr std::size_t kInlineStringMax = 12;

void set_null(duckdb_vector vector, idx_t row)
{
    duckdb_vector_ensure_validity_writable(vector);
    duckdb_validity_set_row_invalid(duckdb_vector_get_validity(vector), row);
}

void set_null_at(duckdb_vector vector, uint64_t *&validity, idx_t row)
{
    if (validity == nullptr) {
        duckdb_vector_ensure_validity_writable(vector);
        validity = duckdb_vector_get_validity(vector);
    }
    duckdb_validity_set_row_invalid(validity, row);
}

// The reader has already made `text` valid UTF-8, so skip DuckDB's check and inline short strings.
void assign_utf8_string(duckdb_vector vector, duckdb_string_t *data, idx_t row,
                        std::string_view text)
{
    if (text.size() <= kInlineStringMax) {
        duckdb_string_t s{};
        s.value.inlined.length = static_cast<uint32_t>(text.size());
        if (!text.empty()) {
            std::memcpy(s.value.inlined.inlined, text.data(), text.size());
        }
        data[row] = s;
    } else {
        duckdb_unsafe_vector_assign_string_element_len(vector, row, text.data(), text.size());
    }
}

struct ListWriter {
    duckdb_vector vector = nullptr;
    duckdb_list_entry *entries = nullptr;
    duckdb_vector child = nullptr;
    duckdb_string_t *child_data = nullptr;
    uint64_t *child_validity = nullptr;
    idx_t size = 0;
    idx_t capacity = 0;

    void reset(duckdb_vector vec)
    {
        vector = vec;
        entries = static_cast<duckdb_list_entry *>(duckdb_vector_get_data(vec));
        size = duckdb_list_vector_get_size(vec);
        capacity = size;
        child = nullptr;
        child_data = nullptr;
        child_validity = nullptr;
    }

    void append(idx_t row, const std::vector<std::string_view> &items, bool empty_as_null)
    {
        const idx_t n = items.size();
        if (n == 0) {
            entries[row] = {size, 0};
            return;
        }
        if (size + n > capacity) {
            capacity = std::max<idx_t>(256, std::max(capacity * 2, size + n));
            if (duckdb_list_vector_reserve(vector, capacity) == DuckDBError) {
                throw std::runtime_error("cannot grow list vector");
            }
            child = duckdb_list_vector_get_child(vector);
            child_data = static_cast<duckdb_string_t *>(duckdb_vector_get_data(child));
            child_validity = nullptr;
        } else if (child == nullptr) {
            child = duckdb_list_vector_get_child(vector);
            child_data = static_cast<duckdb_string_t *>(duckdb_vector_get_data(child));
        }
        for (idx_t i = 0; i < n; i++) {
            if (empty_as_null && items[i].empty()) {
                set_null_at(child, child_validity, size + i);
            } else {
                assign_utf8_string(child, child_data, size + i, items[i]);
            }
        }
        entries[row] = {size, n};
        size += n;
    }

    void finish() const
    {
        if (vector != nullptr) {
            (void)duckdb_list_vector_set_size(vector, size);
        }
    }
};

struct ColumnWriter {
    idx_t column = 0;
    duckdb_vector vector = nullptr;
    void *data = nullptr;
    uint64_t *validity = nullptr;
    ListWriter list;
    std::uint64_t cached_key = std::numeric_limits<std::uint64_t>::max();
    duckdb_string_t cached_str{};
    bool cached_null = false;

    void init(duckdb_vector vec, idx_t col)
    {
        column = col;
        vector = vec;
        validity = nullptr;
        cached_key = std::numeric_limits<std::uint64_t>::max();
        cached_null = false;
        if (col < column_count && columns[col].list) {
            data = nullptr;
            list.reset(vec);
        } else if (col < column_count) {
            data = duckdb_vector_get_data(vec);
        } else {
            data = nullptr;
        }
    }
};

struct LocalState {
    api::FileSystem fs;
    const std::string *filename = nullptr;
    std::uint64_t file_id = 0;
    std::unique_ptr<x12::ByteSource> source;
    std::unique_ptr<x12::Reader> reader;
    std::vector<ColumnWriter> writers;

    bool open_next(const BindData &bind, GlobalState &global)
    {
        reader.reset();
        source.reset();
        const std::size_t input = global.next_input.fetch_add(1);
        if (input >= bind.paths.size()) {
            return false;
        }
        filename = &bind.paths[input];
        file_id++;
        source = std::make_unique<FileSource>(fs.get(), *filename);
        reader = std::make_unique<x12::Reader>(*source, bind.options);
        return true;
    }
};

// Raw envelope bytes: DuckDB stores NULL for anything that is not valid UTF-8.
// Caching per key within the chunk avoids re-validating and re-copying identical values.
void write_cached_text(ColumnWriter &col, idx_t row, std::uint64_t key, std::string_view text)
{
    auto *strings = static_cast<duckdb_string_t *>(col.data);
    if (col.cached_key == key) {
        if (col.cached_null) {
            set_null_at(col.vector, col.validity, row);
        } else {
            strings[row] = col.cached_str;
        }
        return;
    }
    col.cached_key = key;
    if (text.empty()) {
        col.cached_null = true;
        set_null_at(col.vector, col.validity, row);
        return;
    }
    duckdb_vector_assign_string_element_len(col.vector, row, text.data(), text.size());
    col.validity = duckdb_vector_get_validity(col.vector);
    if (col.validity != nullptr && !duckdb_validity_row_is_valid(col.validity, row)) {
        col.cached_null = true;
    } else {
        col.cached_null = false;
        col.cached_str = strings[row];
    }
}

void write_index(ColumnWriter &col, idx_t row, std::uint64_t value)
{
    if (value == 0) {
        set_null_at(col.vector, col.validity, row);
        return;
    }
    static_cast<std::uint64_t *>(col.data)[row] = value;
}

void write_cached_char(ColumnWriter &col, idx_t row, std::uint64_t key, char value)
{
    write_cached_text(col, row, key,
                      value == '\0' ? std::string_view{} : std::string_view(&value, 1));
}

// Writes one column of one segment. `path` is null for in-memory input.
void write_field(ColumnWriter &col, idx_t row, std::uint64_t file_id, const std::string *path,
                 const x12::Reader &reader, const x12::Segment &segment,
                 bool empty_as_null = false)
{
    const x12::Envelope &env = reader.envelope();
    const x12::Delimiters &delimiters = reader.delimiters();
    switch (col.column) {
    case filename:
        write_cached_text(col, row, file_id,
                          path ? std::string_view(*path) : std::string_view{});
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
        assign_utf8_string(col.vector, static_cast<duckdb_string_t *>(col.data), row, segment.tag);
        break;
    case elements:
        col.list.append(row, segment.elements, empty_as_null);
        break;
    case component_separator:
        write_cached_char(col, row, env.interchange_index, delimiters.component);
        break;
    case repetition_separator:
        write_cached_char(col, row, env.interchange_index, delimiters.repetition);
        break;
    case warnings:
        col.list.append(row, segment.warnings, false);
        break;
    default: // A virtual column such as rowid, which we do not provide.
        set_null_at(col.vector, col.validity, row);
        break;
    }
}

// Appends segments as STRUCT rows to the child of a LIST vector, growing it geometrically.
class SegmentListWriter {
public:
    explicit SegmentListWriter(duckdb_vector list)
        : list_(list), size_(duckdb_list_vector_get_size(list)), capacity_(size_)
    {
    }

    [[nodiscard]] idx_t size() const noexcept { return size_; }

    void append(const x12::Reader &reader, const x12::Segment &segment, bool empty_as_null = false)
    {
        if (size_ == capacity_) {
            if (initialized_) {
                fields_[elements - 1].list.finish();
                fields_[warnings - 1].list.finish();
            }
            capacity_ = std::max<idx_t>(64, capacity_ * 2);
            if (duckdb_list_vector_reserve(list_, capacity_) == DuckDBError) {
                throw std::runtime_error("cannot grow list vector");
            }
            refresh_children();
        } else if (!initialized_) {
            refresh_children();
        }
        for (idx_t field = 0; field + 1 < column_count; field++) {
            write_field(fields_[field], size_, 0, nullptr, reader, segment, empty_as_null);
        }
        size_++;
    }

    void finish() const
    {
        if (initialized_) {
            fields_[elements - 1].list.finish();
            fields_[warnings - 1].list.finish();
        }
        (void)duckdb_list_vector_set_size(list_, size_);
    }

private:
    void refresh_children()
    {
        duckdb_vector rows = duckdb_list_vector_get_child(list_);
        for (idx_t field = 0; field + 1 < column_count; field++) {
            fields_[field].init(duckdb_struct_vector_get_child(rows, field), field + 1);
        }
        initialized_ = true;
    }

    duckdb_vector list_;
    idx_t size_;
    idx_t capacity_;
    bool initialized_ = false;
    std::array<ColumnWriter, column_count - 1> fields_{};
};

// ---------------------------------------------------------------------------------------------
// Callbacks

std::optional<api::Value> named(duckdb_bind_info info, const char *name)
{
    api::Value value(duckdb_bind_get_named_parameter(info, name));
    if (!value || duckdb_is_null_value(value.get())) {
        return std::nullopt;
    }
    return value;
}

void bind_options(duckdb_bind_info info, BindData &bind)
{
    if (auto tolerant = named(info, "tolerant")) {
        bind.options.tolerant = duckdb_get_bool(tolerant->get());
    }
    if (auto empty = named(info, "empty_as_null")) {
        bind.empty_as_null = duckdb_get_bool(empty->get());
    }
    if (auto limit = named(info, "max_transaction_bytes")) {
        const std::uint64_t bytes = duckdb_get_uint64(limit->get());
        if (bytes == 0) {
            throw std::invalid_argument("max_transaction_bytes must be positive");
        }
        bind.options.max_transaction_bytes = static_cast<std::size_t>(bytes);
    }
}

api::LogicalType column_type(const ColumnDef &column)
{
    return column.list ? api::list_of(column.type) : api::logical_type(column.type);
}

void add_columns(duckdb_bind_info info)
{
    for (const ColumnDef &column : columns) {
        duckdb_bind_add_result_column(info, column.name, column_type(column).get());
    }
}

duckdb_type type_of(duckdb_value value)
{
    return duckdb_get_type_id(duckdb_get_value_type(value));
}

void bind_read_x12(duckdb_bind_info info)
{
    api::guard(info, duckdb_bind_set_error, [&] {
        auto bind = std::make_unique<BindData>();
        const api::Value arg(duckdb_bind_get_parameter(info, 0));
        if (!arg || duckdb_is_null_value(arg.get())) {
            throw std::invalid_argument("read_x12: path must not be NULL");
        }
        if (type_of(arg.get()) == DUCKDB_TYPE_LIST) {
            const idx_t n = duckdb_get_list_size(arg.get());
            for (idx_t i = 0; i < n; i++) {
                const api::Value item(duckdb_get_list_child(arg.get(), i));
                if (!item || duckdb_is_null_value(item.get())) {
                    throw std::invalid_argument("read_x12: paths must not be NULL");
                }
                if (type_of(item.get()) != DUCKDB_TYPE_VARCHAR) {
                    throw std::invalid_argument("read_x12: paths must be VARCHAR");
                }
                bind->paths.push_back(api::to_string(item.get()));
            }
        } else if (type_of(arg.get()) == DUCKDB_TYPE_VARCHAR) {
            bind->paths.push_back(api::to_string(arg.get()));
        } else {
            throw std::invalid_argument("read_x12: path must be VARCHAR or VARCHAR[]");
        }

        duckdb_client_context context = nullptr;
        duckdb_table_function_get_client_context(info, &context);
        bind->context.reset(context);
        const api::FileSystem fs(duckdb_client_context_get_file_system(bind->context.get()));
        if (!fs) {
            throw std::runtime_error("read_x12: no file system");
        }
        bind_options(info, *bind);
        add_columns(info);
        duckdb_bind_set_bind_data(info, bind.release(), api::destroy<BindData>);
    });
}

void init_global(duckdb_init_info info)
{
    api::guard(info, duckdb_init_set_error, [&] {
        const auto &bind = *static_cast<const BindData *>(duckdb_init_get_bind_data(info));
        auto global = std::make_unique<GlobalState>();
        const idx_t n = duckdb_init_get_column_count(info);
        global->projected.reserve(n);
        for (idx_t i = 0; i < n; i++) {
            global->projected.push_back(duckdb_init_get_column_index(info, i));
        }
        duckdb_init_set_max_threads(info, std::max<idx_t>(1, bind.paths.size()));
        duckdb_init_set_init_data(info, global.release(), api::destroy<GlobalState>);
    });
}

void init_local(duckdb_init_info info)
{
    api::guard(info, duckdb_init_set_error, [&] {
        const auto &bind = *static_cast<const BindData *>(duckdb_init_get_bind_data(info));
        auto local = std::make_unique<LocalState>();
        local->fs.reset(duckdb_client_context_get_file_system(bind.context.get()));
        if (!local->fs) {
            throw std::runtime_error("read_x12: no file system");
        }
        duckdb_init_set_init_data(info, local.release(), api::destroy<LocalState>);
    });
}

void scan(duckdb_function_info info, duckdb_data_chunk output)
{
    auto &bind = *static_cast<const BindData *>(duckdb_function_get_bind_data(info));
    auto &global = *static_cast<GlobalState *>(duckdb_function_get_init_data(info));
    auto &local = *static_cast<LocalState *>(duckdb_function_get_local_init_data(info));
    idx_t row = 0;
    api::guard(info, duckdb_function_set_error, [&] {
        const idx_t capacity = duckdb_vector_size();
        local.writers.resize(global.projected.size());
        for (idx_t i = 0; i < global.projected.size(); i++) {
            local.writers[i].init(duckdb_data_chunk_get_vector(output, i), global.projected[i]);
        }
        while (row < capacity) {
            if (!local.reader && !local.open_next(bind, global)) {
                break;
            }
            const x12::Segment *segment = nullptr;
            try {
                segment = local.reader->next();
            } catch (const std::exception &e) {
                std::string message = e.what();
                if (local.filename) {
                    message += " in '" + *local.filename + "'";
                }
                throw std::runtime_error(message);
            }
            if (segment == nullptr) {
                local.reader.reset();
                continue;
            }
            for (ColumnWriter &col : local.writers) {
                write_field(col, row, local.file_id, local.filename, *local.reader, *segment,
                            bind.empty_as_null);
            }
            row++;
        }
        for (const ColumnWriter &col : local.writers) {
            col.list.finish();
        }
    });
    duckdb_data_chunk_set_size(output, row);
}

bool is_valid(const uint64_t *validity, idx_t row)
{
    return validity == nullptr ||
           duckdb_validity_row_is_valid(const_cast<uint64_t *>(validity), row);
}

// x12_parse(content [, tolerant [, empty_as_null]]): every segment of one in-memory X12 document.
void parse(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output)
{
    api::guard(info, duckdb_scalar_function_set_error, [&] {
        const idx_t count = duckdb_data_chunk_get_size(input);
        duckdb_vector content = duckdb_data_chunk_get_vector(input, 0);
        auto *texts = static_cast<duckdb_string_t *>(duckdb_vector_get_data(content));
        const uint64_t *text_validity = duckdb_vector_get_validity(content);
        const bool *tolerant = nullptr;
        const uint64_t *tolerant_validity = nullptr;
        if (duckdb_data_chunk_get_column_count(input) > 1) {
            duckdb_vector flag = duckdb_data_chunk_get_vector(input, 1);
            tolerant = static_cast<const bool *>(duckdb_vector_get_data(flag));
            tolerant_validity = duckdb_vector_get_validity(flag);
        }
        const bool *empty_as_null = nullptr;
        const uint64_t *empty_validity = nullptr;
        if (duckdb_data_chunk_get_column_count(input) > 2) {
            duckdb_vector flag = duckdb_data_chunk_get_vector(input, 2);
            empty_as_null = static_cast<const bool *>(duckdb_vector_get_data(flag));
            empty_validity = duckdb_vector_get_validity(flag);
        }

        auto *entries = static_cast<duckdb_list_entry *>(duckdb_vector_get_data(output));
        SegmentListWriter writer(output);
        for (idx_t row = 0; row < count; row++) {
            if (!is_valid(text_validity, row) ||
                (tolerant != nullptr && !is_valid(tolerant_validity, row)) ||
                (empty_as_null != nullptr && !is_valid(empty_validity, row))) {
                set_null(output, row);
                continue;
            }
            const std::string_view text(duckdb_string_t_data(&texts[row]),
                                        duckdb_string_t_length(texts[row]));
            x12::MemorySource source(text);
            x12::Options options;
            options.tolerant = tolerant != nullptr && tolerant[row];
            const bool nulls = empty_as_null != nullptr && empty_as_null[row];
            x12::Reader reader(source, options);
            const idx_t start = writer.size();
            try {
                while (const x12::Segment *segment = reader.next()) {
                    writer.append(reader, *segment, nulls);
                }
            } catch (const std::exception &e) {
                throw std::runtime_error(std::string("x12_parse: ") + e.what());
            }
            entries[row] = {start, writer.size() - start};
        }
        writer.finish();
    });
}

// x12_pair(elements, start_idx, qualifier): value paired with the first matching qualifier
// starting at 1-based start_idx (stepping by 2). Returns NULL when absent or on NULL inputs.
void pair(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output)
{
    api::guard(info, duckdb_scalar_function_set_error, [&] {
        const idx_t count = duckdb_data_chunk_get_size(input);
        duckdb_vector list_vec = duckdb_data_chunk_get_vector(input, 0);
        const auto *entries = static_cast<const duckdb_list_entry *>(duckdb_vector_get_data(list_vec));
        const uint64_t *list_validity = duckdb_vector_get_validity(list_vec);
        duckdb_vector child = duckdb_list_vector_get_child(list_vec);
        auto *child_strings = static_cast<duckdb_string_t *>(duckdb_vector_get_data(child));
        const uint64_t *child_validity = duckdb_vector_get_validity(child);

        duckdb_vector start_vec = duckdb_data_chunk_get_vector(input, 1);
        const auto *starts = static_cast<const int64_t *>(duckdb_vector_get_data(start_vec));
        const uint64_t *start_validity = duckdb_vector_get_validity(start_vec);

        duckdb_vector qual_vec = duckdb_data_chunk_get_vector(input, 2);
        auto *quals = static_cast<duckdb_string_t *>(duckdb_vector_get_data(qual_vec));
        const uint64_t *qual_validity = duckdb_vector_get_validity(qual_vec);

        for (idx_t row = 0; row < count; row++) {
            if (!is_valid(list_validity, row) || !is_valid(start_validity, row) ||
                !is_valid(qual_validity, row) || starts[row] < 1) {
                set_null(output, row);
                continue;
            }
            const auto start = static_cast<idx_t>(starts[row] - 1);
            const duckdb_list_entry entry = entries[row];
            const std::string_view want(duckdb_string_t_data(&quals[row]),
                                        duckdb_string_t_length(quals[row]));
            bool found = false;
            for (idx_t i = start; i + 1 < entry.length; i += 2) {
                const idx_t q_idx = entry.offset + i;
                if (!is_valid(child_validity, q_idx)) {
                    continue;
                }
                const std::string_view q(duckdb_string_t_data(&child_strings[q_idx]),
                                         duckdb_string_t_length(child_strings[q_idx]));
                if (q == want) {
                    const idx_t v_idx = q_idx + 1;
                    if (!is_valid(child_validity, v_idx)) {
                        set_null(output, row);
                    } else {
                        const std::string_view val(duckdb_string_t_data(&child_strings[v_idx]),
                                                   duckdb_string_t_length(child_strings[v_idx]));
                        duckdb_vector_assign_string_element_len(output, row, val.data(),
                                                                val.size());
                    }
                    found = true;
                    break;
                }
            }
            if (!found) {
                set_null(output, row);
            }
        }
    });
}

api::LogicalType segment_list_type()
{
    std::vector<api::LogicalType> owned;
    std::vector<duckdb_logical_type> types;
    std::vector<const char *> names;
    for (std::size_t i = 1; i < columns.size(); i++) {
        owned.push_back(column_type(columns[i]));
        types.push_back(owned.back().get());
        names.push_back(columns[i].name);
    }
    const api::LogicalType row(duckdb_create_struct_type(types.data(), names.data(), types.size()));
    return api::LogicalType(duckdb_create_list_type(row.get()));
}

void register_read_x12(duckdb_connection connection)
{
    const api::TableFunction function(duckdb_create_table_function());
    duckdb_table_function_set_name(function.get(), "read_x12");
    duckdb_table_function_add_parameter(function.get(), api::logical_type(DUCKDB_TYPE_ANY).get());
    duckdb_table_function_add_named_parameter(function.get(), "tolerant",
                                              api::logical_type(DUCKDB_TYPE_BOOLEAN).get());
    duckdb_table_function_add_named_parameter(function.get(), "empty_as_null",
                                              api::logical_type(DUCKDB_TYPE_BOOLEAN).get());
    duckdb_table_function_add_named_parameter(function.get(), "max_transaction_bytes",
                                              api::logical_type(DUCKDB_TYPE_UBIGINT).get());
    duckdb_table_function_set_bind(function.get(), bind_read_x12);
    duckdb_table_function_set_init(function.get(), init_global);
    duckdb_table_function_set_local_init(function.get(), init_local);
    duckdb_table_function_set_function(function.get(), scan);
    duckdb_table_function_supports_projection_pushdown(function.get(), true);
    if (duckdb_register_table_function(connection, function.get()) == DuckDBError) {
        throw std::runtime_error("cannot register read_x12");
    }
}

void register_x12_parse(duckdb_connection connection)
{
    const api::ScalarFunctionSet set(duckdb_create_scalar_function_set("x12_parse"));
    const api::LogicalType result = segment_list_type();
    for (const duckdb_type content : {DUCKDB_TYPE_VARCHAR, DUCKDB_TYPE_BLOB}) {
        for (int flags = 0; flags <= 2; flags++) {
            const api::ScalarFunction function(duckdb_create_scalar_function());
            duckdb_scalar_function_set_name(function.get(), "x12_parse");
            duckdb_scalar_function_add_parameter(function.get(), api::logical_type(content).get());
            for (int i = 0; i < flags; i++) {
                duckdb_scalar_function_add_parameter(
                    function.get(), api::logical_type(DUCKDB_TYPE_BOOLEAN).get());
            }
            duckdb_scalar_function_set_return_type(function.get(), result.get());
            duckdb_scalar_function_set_function(function.get(), parse);
            if (duckdb_add_scalar_function_to_set(set.get(), function.get()) == DuckDBError) {
                throw std::runtime_error("cannot add an x12_parse overload");
            }
        }
    }
    if (duckdb_register_scalar_function_set(connection, set.get()) == DuckDBError) {
        throw std::runtime_error("cannot register x12_parse");
    }
}

void register_x12_pair(duckdb_connection connection)
{
    const api::ScalarFunction function(duckdb_create_scalar_function());
    duckdb_scalar_function_set_name(function.get(), "x12_pair");
    duckdb_scalar_function_add_parameter(function.get(), api::list_of(DUCKDB_TYPE_VARCHAR).get());
    duckdb_scalar_function_add_parameter(function.get(), api::logical_type(DUCKDB_TYPE_BIGINT).get());
    duckdb_scalar_function_add_parameter(function.get(), api::logical_type(DUCKDB_TYPE_VARCHAR).get());
    duckdb_scalar_function_set_return_type(function.get(), api::logical_type(DUCKDB_TYPE_VARCHAR).get());
    duckdb_scalar_function_set_function(function.get(), pair);
    if (duckdb_register_scalar_function(connection, function.get()) == DuckDBError) {
        throw std::runtime_error("cannot register x12_pair");
    }
}

} // namespace

void register_functions(duckdb_connection connection)
{
    register_read_x12(connection);
    register_x12_parse(connection);
    register_x12_pair(connection);
}

} // namespace duckdb_x12
