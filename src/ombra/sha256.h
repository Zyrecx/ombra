// SHA-256 in lowercase hex. What can't be read or hashed gives an empty string.
#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace ombra {

class DiskFile;

std::string Sha256Hex(std::string_view data);
std::string Sha256File(const std::wstring& path);
std::string Sha256OfFile(const DiskFile& file);  // all of it, wherever it is read or written next

// Piece by piece. The system's own: sha256_win.cpp and sha256_linux.cpp.
class Sha256 {
public:
    Sha256();
    ~Sha256();
    Sha256(const Sha256&)            = delete;
    Sha256& operator=(const Sha256&) = delete;

    void        Update(const void* data, size_t size);
    std::string Finish();  // once, last

private:
    struct Impl;
    const std::unique_ptr<Impl> impl_;
};

}  // namespace ombra
