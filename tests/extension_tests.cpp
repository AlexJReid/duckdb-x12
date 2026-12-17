// Loads the built extension into libduckdb and checks it through SQL.
// Usage: extension_tests <x12.duckdb_extension> <fixtures-dir>
#include "duckdb.h"

#include <iostream>
#include <optional>
#include <string>

namespace {

int failures = 0;
duckdb_connection con = nullptr;
std::string fixtures;

struct Outcome {
    std::optional<std::string> value; // First cell, as text; nullopt for NULL or no rows.
    std::optional<std::string> error;
};

Outcome run(const std::string &sql)
{
    duckdb_result result;
    Outcome out;
    if (duckdb_query(con, sql.c_str(), &result) == DuckDBError) {
        out.error = duckdb_result_error(&result);
    } else if (duckdb_row_count(&result) > 0 && !duckdb_value_is_null(&result, 0, 0)) {
        char *text = duckdb_value_varchar(&result, 0, 0);
        out.value = text;
        duckdb_free(text);
    }
    duckdb_destroy_result(&result);
    return out;
}

std::string fixture(const std::string &name) { return "'" + fixtures + "/" + name + "'"; }

void expect(const std::string &sql, const std::string &want)
{
    const Outcome got = run(sql);
    if (got.error || got.value != want) {
        std::cerr << "FAIL " << sql << "\n  want " << want << "\n  got  "
                  << (got.error ? "error: " + *got.error : got.value.value_or("NULL")) << "\n";
        failures++;
    }
}

void expect_error(const std::string &sql, const std::string &fragment)
{
    const Outcome got = run(sql);
    if (!got.error || got.error->find(fragment) == std::string::npos) {
        std::cerr << "FAIL " << sql << "\n  want error containing " << fragment << "\n  got  "
                  << got.error.value_or("no error") << "\n";
        failures++;
    }
}

} // namespace

int main(int argc, char **argv)
{
    if (argc != 3) {
        std::cerr << "usage: extension_tests <x12.duckdb_extension> <fixtures-dir>\n";
        return 2;
    }
    fixtures = argv[2];

    duckdb_config config;
    duckdb_create_config(&config);
    duckdb_set_config(config, "allow_unsigned_extensions", "true");
    duckdb_database db;
    char *open_error = nullptr;
    if (duckdb_open_ext(nullptr, &db, config, &open_error) == DuckDBError) {
        std::cerr << "cannot open DuckDB: " << (open_error ? open_error : "?") << "\n";
        return 1;
    }
    duckdb_destroy_config(&config);
    duckdb_connect(db, &con);

    const Outcome load = run(std::string("LOAD '") + argv[1] + "'");
    if (load.error) {
        std::cerr << "LOAD failed: " << *load.error << "\n";
        return 1;
    }

    expect("SELECT extension_version FROM duckdb_extensions() WHERE extension_name = 'x12'",
           DUCKDB_X12_EXTENSION_VERSION);

    const std::string s855 = fixture("order_ack_855.edi");
    expect("SELECT count(*) FROM read_x12(" + s855 + ")", "14");
    expect("SELECT string_agg(tag, ' ' ORDER BY segment_index) FROM read_x12(" + s855 +
               ") WHERE segment_index <= 4",
           "ISA GS ST BAK");
    expect("SELECT elements[7] FROM read_x12(" + s855 +
               ") WHERE tag = 'PO1' ORDER BY segment_index LIMIT 1",
           "SKU-4410");
    expect("SELECT elements[5] IS NOT NULL AND elements[5] = '' FROM read_x12(" + s855 +
               ") WHERE tag = 'PO1' LIMIT 1",
           "true");
    expect("SELECT elements[5] IS NULL FROM read_x12(" + s855 +
               ", empty_as_null = true) WHERE tag = 'PO1' LIMIT 1",
           "true");
    expect("SELECT elements[7] FROM read_x12(" + s855 +
               ", empty_as_null = true) WHERE tag = 'PO1' ORDER BY segment_index LIMIT 1",
           "SKU-4410");
    expect("SELECT x12_parse(content, false, true)[5].elements[5] IS NULL FROM read_text(" + s855 +
               ")",
           "true");

    // x12_pair: order-independent (qualifier, value) lookup.
    const std::string s810 = fixture("invoice_810_legacy.edi");
    expect("SELECT string_agg(x12_pair(elements, 6, 'VN'), ',' ORDER BY segment_index) FROM "
           "read_x12(" +
               s810 + ") WHERE tag = 'IT1'",
           "SKU-4410,SKU-7825");
    expect("SELECT string_agg(x12_pair(elements, 6, 'UP'), ',' ORDER BY segment_index) FROM "
           "read_x12(" +
               s810 + ") WHERE tag = 'IT1'",
           "012345678905,098765432109");
    expect("SELECT x12_pair(elements, 6, 'BP') IS NULL FROM read_x12(" + s810 +
               ") WHERE tag = 'IT1' LIMIT 1",
           "true");
    expect("SELECT x12_pair(['a', 'VN', '123', 'UP'], 2, 'UP') IS NULL", "true");
    expect("SELECT x12_pair(['VN', ''], 1, 'VN') = ''", "true");
    expect("SELECT x12_pair(['VN', NULL], 1, 'VN') IS NULL", "true");
    expect("SELECT x12_pair([NULL, 'x', 'VN', '123'], 1, 'VN')", "123");
    expect("SELECT x12_pair(NULL::VARCHAR[], 1, 'VN') IS NULL", "true");
    expect("SELECT x12_pair(['VN', '123'], 0, 'VN') IS NULL", "true");
    expect("SELECT x12_pair(['VN', '123'], -5, 'VN') IS NULL", "true");
    expect("SELECT x12_pair(['VN', '123'], NULL::BIGINT, 'VN') IS NULL", "true");
    expect("SELECT x12_pair(['VN', '123'], 1, NULL::VARCHAR) IS NULL", "true");
    expect("SELECT count(*) FROM (SELECT x12_parse(content, f) AS p FROM read_text(" + s855 +
               "), (VALUES (false), (NULL::BOOLEAN)) AS t(f)) WHERE p IS NULL",
           "1");
    expect_error("SELECT * FROM read_x12(123)", "read_x12: path must be VARCHAR");
    expect_error("SELECT * FROM read_x12([123])", "read_x12: paths must be VARCHAR");
    expect("SELECT transaction_type || '/' || transaction_control || '/' || version FROM read_x12(" +
               s855 + ") WHERE tag = 'BAK'",
           "855/0001/004010");
    expect("SELECT sender_id || '>' || receiver_id FROM read_x12(" + s855 + ") WHERE tag = 'ISA'",
           "APEX_SUPPLY>NORTHSTAR_RET");
    expect("SELECT count(*) FROM read_x12(" + s855 + ") WHERE transaction_index IS NULL", "4");
    expect("SELECT component_separator FROM read_x12(" + s855 + ") LIMIT 1", ":");
    expect("SELECT filename = " + s855 + " FROM read_x12(" + s855 + ") LIMIT 1", "true");

    // Several files, read in parallel.
    expect("SELECT count(DISTINCT filename) FROM read_x12([" + s855 + ", " +
               fixture("catalog_832.edi") + ", " + fixture("claims_837_multi.edi") + "])",
           "3");
    expect("SELECT max(interchange_index) FROM read_x12(" + fixture("claims_837_multi.edi") + ")",
           "2");

    // x12_parse: a scalar over any text or blob, so globs and columns come from DuckDB itself.
    expect("SELECT len(x12_parse(content)) FROM read_text(" + s855 + ")", "14");
    expect("SELECT x12_parse(content)[5].elements[7] FROM read_text(" + s855 + ")", "SKU-4410");
    expect("SELECT x12_parse(content)[3].transaction_type FROM read_text(" + s855 + ")", "855");
    expect("SELECT x12_parse(NULL::VARCHAR) IS NULL", "true");
    const std::string glob = "'" + fixtures + "/catalog_832*.edi'";
    const std::string globbed =
        "[" + fixture("catalog_832.edi") + ", " + fixture("catalog_832_cp1252.edi") + "]";
    expect("SELECT count(*) FROM read_blob(" + glob + ")", "2");
    expect("SELECT count(*) FROM read_blob(" + glob + ") f, unnest(x12_parse(f.content))",
           run("SELECT count(*) FROM read_x12(" + globbed + ")").value.value_or("?"));
    expect("SELECT len(x12_parse(content)) FROM read_blob(" + fixture("catalog_832_cp1252.edi") +
               ")",
           run("SELECT count(*) FROM read_x12(" + fixture("catalog_832_cp1252.edi") + ")")
               .value.value_or("?"));
    expect("SELECT len(list_filter(x12_parse(content, true), lambda s: len(s.warnings) > 0)) FROM "
           "read_text(" +
               fixture("warn_855_ge_control.edi") + ")",
           "1");
    expect_error("SELECT x12_parse(content) FROM read_text(" +
                     fixture("invalid_855_se_count.edi") + ")",
                 "x12_parse: X12.ENVELOPE.SE_COUNT");

    // Validation.
    expect_error("SELECT * FROM read_x12(" + fixture("invalid_855_se_count.edi") + ")",
                 "X12.ENVELOPE.SE_COUNT at segment");
    expect_error("SELECT * FROM read_x12(" + fixture("invalid_855_se_count.edi") + ")",
                 "invalid_855_se_count.edi");
    expect("SELECT tag || ':' || warnings[1] FROM read_x12(" + fixture("warn_855_ge_control.edi") +
               ", tolerant = true) WHERE len(warnings) > 0",
           "GE:X12.ENVELOPE.GE_CONTROL");
    expect("SELECT count(*) FROM read_x12(" + fixture("catalog_832_cp1252.edi") +
               ") WHERE list_contains(warnings, 'X12.TEXT.WINDOWS_1252')",
           "2");
    expect_error("SELECT * FROM read_x12(" + s855 + ", max_transaction_bytes = 64)",
                 "X12.LIMIT.TRANSACTION_TOO_LARGE");
    expect_error("SELECT * FROM read_x12('/nonexistent/file.edi')", "file.edi");

    duckdb_disconnect(&con);
    duckdb_close(&db);
    std::cout << (failures == 0 ? "ok   extension\n" : "FAIL extension\n");
    return failures == 0 ? 0 : 1;
}
