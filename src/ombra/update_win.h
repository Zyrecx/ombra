// Windows' own part of update.h.
#pragma once

#include <windows.h>

#include <string>

namespace ombra {

// Sha256File of an open file (read access), from its current position to the end.
std::string Sha256OfFile(HANDLE file);

}  // namespace ombra
