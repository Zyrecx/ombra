#include "ombra/display_id.h"

#include <algorithm>

namespace ombra {

// "\\?\DISPLAY#AOCB403#5&3935d9ea&0&UID4352#{...}": the maker and model stand second. Empty: not such a path.
static std::string ModelOf(const std::string& id) {
    const size_t from = id.find('#');
    const size_t to   = from == std::string::npos ? from : id.find('#', from + 1);
    return to == std::string::npos ? std::string() : id.substr(from + 1, to - from - 1);
}

int FindDisplay(const std::vector<ActiveDisplay>& displays, const std::string& id, bool alike) {
    if (id.empty()) return -1;
    const std::string model = ModelOf(id);
    int               twin = -1, count = 0;
    for (size_t i = 0; i < displays.size(); ++i) {
        if (displays[i].id == id) return static_cast<int>(i);
        if (!model.empty() && ModelOf(displays[i].id) == model) {
            twin = static_cast<int>(i);
            ++count;
        }
    }
    return count == 1 && !alike ? twin : -1;
}

bool HasTwin(const std::vector<ActiveDisplay>& displays, const std::string& id) {
    const std::string model = ModelOf(id);
    return !model.empty() && std::any_of(displays.begin(), displays.end(),
                                         [&](const ActiveDisplay& d) { return d.id != id && ModelOf(d.id) == model; });
}

}  // namespace ombra
