// Modules that are files: `import geom;` is geom.cb next to the file that says so.
#pragma once
#include "tree.hpp"

namespace cb {

bool read_file(const std::string& path, std::string& bytes);       // path is UTF-8
std::string full_path(const std::string& path);
std::string sibling_path(const std::string& from, const std::string& name);

}  // namespace cb
