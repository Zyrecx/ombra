// What CopyAddonFolder asks of the system: addon_dev_win.cpp and addon_dev_linux.cpp each answer it.
#pragma once

#include "ombra/addon_dev.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace ombra::addon_dev_detail {

struct CopyItem {
    std::filesystem::path rel;  // below the folder; on Linux the name's own bytes, UTF-8 or not
    bool                  dir = false;
};

// Lists `from`, folders before what they hold, and adds up its files' sizes. A developer's folder or a bundled
// one: a linked folder (junction, symlink) is skipped, since it may loop or leave the tree, and a linked file
// counts as what it points to, as builds that link their output expect. An install refuses any link or
// hard-linked file: the add-on would get to read what it points to. False with `error` past the caps, on a
// broken link, or on a link in an install.
bool ListFolder(const std::wstring& from, AddonFolderSource source, std::vector<CopyItem>& out, uint64_t& bytes,
                std::string& error);

// Copies what ListFolder listed into `slot`, an empty folder. What became a link since then fails an install.
bool CopyItems(const std::wstring& from, const std::wstring& slot, AddonFolderSource source,
               const std::vector<CopyItem>& items, std::string& error);

// Shared by both, in addon_dev.cpp.
const char* LogTag(AddonFolderSource source);
bool        WithinCaps(size_t items, uint64_t bytes, AddonFolderSource source, std::string& error);
std::string LinkRefused(const std::filesystem::path& rel);
std::string LinkBroken(const std::filesystem::path& rel);

}  // namespace ombra::addon_dev_detail
