#include "ombra-ui/drives.h"

#include "ombra-ui/ui/system.h"
#include "ombra-ui/ui/widget.h"  // FormatMemory
#include "ombra/i18n.h"

#include <algorithm>

namespace ombra_ui {

using ombra::Tr;
using ombra::TrF;

std::wstring SuggestRingFile(const DriveList& list, int64_t needed, std::wstring* why) {
    const Drive *best = nullptr, *best_hdd = nullptr;
    for (const Drive& d : list.drives) {
        if (d.free_bytes == 0) continue;
        if (!best || d.free_bytes > best->free_bytes) best = &d;
        if (d.spinning == true && d.free_bytes > static_cast<uint64_t>(needed) * 2 &&
            (!best_hdd || d.free_bytes > best_hdd->free_bytes))
            best_hdd = &d;
    }
    if (!best) return L"";
    const bool all_ssd = !list.more && std::all_of(list.drives.begin(), list.drives.end(), [](const Drive& d) { return d.spinning == false; });
    if (why) *why = best_hdd                         ? Tr(L"A hard drive, with the most room.")
                  : all_ssd && list.drives.size() > 1 ? Tr(L"Most free space. All your drives are SSDs.")
                  : all_ssd                           ? Tr(L"Your only drive, an SSD.")
                                                      : Tr(L"Most free space.");
    return (best_hdd ? best_hdd : best)->ring_file;
}

std::wstring FreeSpaceText(const std::wstring& folder) {
    std::wstring there = folder;
    const auto   free  = FreeBytesNear(there);
    if (!free) return L"";
    const std::wstring amount = FormatMemory(static_cast<double>(*free));
    const std::wstring drive  = DriveName(there);
    return drive.empty() ? TrF(L"{0} free", {amount}) : TrF(L"{0} free on {1}", {amount, drive});
}

}  // namespace ombra_ui
