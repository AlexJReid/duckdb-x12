#pragma once

#include <string>
#include <string_view>

namespace x12 {

[[nodiscard]] bool is_utf8(std::string_view text) noexcept;

// Appends `text` decoded as Windows-1252 (WHATWG index) as UTF-8. The five bytes the index leaves
// undefined map to the C1 control of the same value, so every byte decodes and none is lost.
void append_windows_1252(std::string &out, std::string_view text);

} // namespace x12
