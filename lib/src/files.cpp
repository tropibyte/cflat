#include "files.hpp"

#include <filesystem>
#include <fstream>
#include <iterator>

namespace cb {

namespace fs = std::filesystem;

bool read_file(const std::string& path, std::string& bytes)
{
    std::error_code ec;
    fs::path p = fs::u8path(path);
    if (fs::is_directory(p, ec)) return false;
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    bytes.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return !f.bad();
}

std::string full_path(const std::string& path)
{
    std::error_code ec;
    fs::path p = fs::absolute(fs::u8path(path), ec);
    return (ec ? fs::u8path(path) : p).lexically_normal().u8string();
}

std::string sibling_path(const std::string& from, const std::string& name)
{
    size_t cut = from.find_last_of("/\\");
    return (cut == std::string::npos ? "" : from.substr(0, cut + 1)) + name + ".cb";
}

}  // namespace cb
