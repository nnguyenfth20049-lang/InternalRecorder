#pragma once

// Toàn bộ thao tác file/đường dẫn của mod đi qua lớp mỏng này (asp::fs),
// để nếu chữ ký hàm asp::fs khác đi chỉ cần sửa đúng một chỗ.

#include <asp/fs.hpp>
#include <filesystem>
#include <system_error>

namespace fsx {

using Path = std::filesystem::path;

inline bool exists(Path const& p) {
    std::error_code ec;
    bool r = asp::fs::exists(p, ec);
    return !ec && r;
}

inline bool remove(Path const& p) {
    std::error_code ec;
    asp::fs::remove(p, ec);
    return !ec;
}

inline bool createDirs(Path const& p) {
    std::error_code ec;
    asp::fs::create_directories(p, ec);
    return !ec;
}

inline bool copyOverwrite(Path const& from, Path const& to) {
    std::error_code ec;
    asp::fs::copy_file(from, to, std::filesystem::copy_options::overwrite_existing, ec);
    return !ec;
}

} // namespace fsx
