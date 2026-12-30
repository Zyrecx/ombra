#include "ombra/notice_log.h"
#include "ombra/displays_down.h"
#include "ombra/files.h"
#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/util.h"

#include <algorithm>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace fs = std::filesystem;

namespace ombra {

std::wstring NoticesPath() {
    const std::wstring& base = Instance().data_dir;
    return base.empty() ? std::wstring() : JoinPath(base, L"notices.json");
}

namespace {

// The file's lock across processes (the engine's threads and an export process), per instance.
// One whose holder died leaves the file whole.
class NoticesLock : public NamedLock {
public:
    // Short: callers include the supervisor's watchdog. A holder only reads or writes ~4 KB.
    NoticesLock() : NamedLock(Instance().instance_mutex + L"-notices", 500) {
        if (!held()) Log::Warn("notices: couldn't get the list's lock");
    }
};

struct NoticeFile {
    std::vector<Notice> notices;  // oldest first
    uint64_t            next_id = 1;
};

NoticeFile ReadFileLocked(const std::wstring& path) {
    NoticeFile f;
    std::ifstream in(fs::path(path), std::ios::binary);
    if (!in) return f;  // none yet
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    JsonValue root;
    try {
        root = ParseJson(text);
    } catch (const std::string& e) {
        // Kept aside, and the new ids start past any it could have held (the clock in seconds is
        // far above a count of 20-entry lists), so an id the UI still shows never names a new entry.
        Log::Warn("notices: %ls is malformed (%s), starting over", path.c_str(), e.c_str());
        in.close();
        RenameOver(path, path + L".bad");
        f.next_id = static_cast<uint64_t>((std::max)(int64_t{1}, static_cast<int64_t>(std::time(nullptr))));
        return f;
    }
    f.notices = NoticesFromJson(root);
    if (const JsonValue* n = root.Find("next_id"); n && n->type == JsonValue::Type::Number && n->num >= 1)
        f.next_id = static_cast<uint64_t>(n->num);
    for (const Notice& n : f.notices) f.next_id = (std::max)(f.next_id, n.id + 1);
    return f;
}

bool WriteFileLocked(const std::wstring& path, const NoticeFile& f) {
    JsonValue root = NoticesToJson(f.notices);
    root.Set("next_id", JsonValue::MakeNum(static_cast<double>(f.next_id)));
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    const std::wstring tmp = path + L".tmp";
    {
        std::ofstream out(fs::path(tmp), std::ios::binary | std::ios::trunc);
        WriteJson(out, root);
        out << '\n';
        out.close();
        if (!out) {
            Log::Warn("notices: couldn't write %ls", tmp.c_str());
            RemoveFile(tmp);
            return false;
        }
    }
    if (!RenameOver(tmp, path, /*to_disk=*/true)) {
        Log::Warn("notices: couldn't save %ls (%d)", path.c_str(), LastFileError());
        RemoveFile(tmp);
        return false;
    }
    return true;
}

}  // namespace

JsonValue NoticesToJson(const std::vector<Notice>& notices) {
    JsonValue list = JsonValue::MakeArray();
    for (const Notice& n : notices) {
        JsonValue e = JsonValue::MakeObject();
        e.Set("id", JsonValue::MakeNum(static_cast<double>(n.id)));
        e.Set("time", JsonValue::MakeNum(static_cast<double>(n.unix_time)));
        e.Set("event", JsonValue::MakeStr(NarrowUtf8(n.event)));
        const NoticeParams& p = n.params;
        if (!p.app.empty()) e.Set("app", JsonValue::MakeStr(NarrowUtf8(p.app)));
        if (!p.game.empty()) e.Set("game", JsonValue::MakeStr(NarrowUtf8(p.game)));
        if (!p.reason.empty()) e.Set("reason", JsonValue::MakeStr(NarrowUtf8(p.reason)));
        if (!p.last_resort.folder.empty()) {
            e.Set("folder", JsonValue::MakeStr(NarrowUtf8(p.last_resort.folder)));
            e.Set("folder_reason", JsonValue::MakeStr(RefusalName(p.last_resort.reason)));
        }
        if (p.seconds > 0) e.Set("seconds", JsonValue::MakeNum(p.seconds));
        if (p.count) e.Set("count", JsonValue::MakeNum(p.count));
        if (p.partly.Any()) {
            JsonValue v = JsonValue::MakeObject();
            v.Set("saved", JsonValue::MakeNum(p.partly.saved));
            v.Set("of", JsonValue::MakeNum(p.partly.of));
            v.Set("displays", JsonValue::MakeBool(p.partly.displays));
            v.Set("retry", JsonValue::MakeBool(p.partly.retry));
            e.Set("partly", std::move(v));
        }
        if (p.displays_down.Any()) e.Set("displays", DisplaysDownToJson(p.displays_down));
        list.arr.push_back(std::move(e));
    }
    JsonValue root = JsonValue::MakeObject();
    root.Set("notices", std::move(list));
    return root;
}

std::vector<Notice> NoticesFromJson(const JsonValue& root) {
    std::vector<Notice> out;
    const JsonValue* list = root.Find("notices");
    if (!list || list->type != JsonValue::Type::Array) return out;
    const auto str = [](const JsonValue& o, const char* key) {
        const JsonValue* v = o.Find(key);
        return v && v->type == JsonValue::Type::String ? WideFromUtf8(v->str) : std::wstring();
    };
    // An untrusted file: a number outside [0, 2^53] (negative, NaN, huge) reads as 0, so no cast
    // below overflows and an id never wraps next_id.
    const auto num = [](const JsonValue& o, const char* key) {
        const JsonValue* v = o.Find(key);
        if (!v || v->type != JsonValue::Type::Number || !(v->num >= 0 && v->num <= 9007199254740992.0)) return 0.0;
        return v->num;
    };
    for (const JsonValue& e : list->arr) {
        Notice n;
        n.id        = static_cast<uint64_t>(num(e, "id"));
        n.unix_time = static_cast<int64_t>(num(e, "time"));
        n.event     = str(e, "event");
        if (!n.id || n.event.empty()) continue;
        n.params.app    = str(e, "app");
        n.params.game   = str(e, "game");
        n.params.reason = str(e, "reason");
        n.params.last_resort.folder = str(e, "folder");
        if (const JsonValue* r = e.Find("folder_reason"); r && r->type == JsonValue::Type::String)
            n.params.last_resort.reason = RefusalFromName(r->str);
        n.params.seconds = num(e, "seconds");
        n.params.count   = static_cast<uint32_t>(num(e, "count"));
        n.params.displays_down = DisplaysDownFromJson(e.Find("displays"));
        if (const JsonValue* v = e.Find("partly"); v && v->type == JsonValue::Type::Object) {
            const auto flag = [&](const char* key) {
                const JsonValue* b = v->Find(key);
                return b && b->type == JsonValue::Type::Bool && b->b;
            };
            const auto count = [&](const char* key) { return static_cast<uint32_t>((std::min)(num(*v, key), 1e6)); };
            const PartlySaved read{count("saved"), count("of"), flag("displays"), flag("retry")};
            if (read.Any()) n.params.partly = read;
        }
        out.push_back(std::move(n));
    }
    return out;
}

void PruneNotices(std::vector<Notice>& notices, int64_t now_unix) {
    const int64_t oldest = now_unix - kNoticeMaxAgeDays * 24 * 3600;
    std::erase_if(notices, [oldest](const Notice& n) { return n.unix_time < oldest; });
    if (notices.size() > kMaxNotices) notices.erase(notices.begin(), notices.end() - kMaxNotices);
}

bool RecordNotice(const std::wstring& event, const NoticeParams& params, int64_t now_unix) {
    const std::wstring path = NoticesPath();
    if (path.empty()) return false;
    NoticesLock lock;
    if (!lock.held()) return false;
    NoticeFile f = ReadFileLocked(path);
    f.notices.push_back({f.next_id++, now_unix, event, params});
    PruneNotices(f.notices, now_unix);
    return WriteFileLocked(path, f);
}

std::vector<Notice> ListNotices(int64_t now_unix) {
    const std::wstring path = NoticesPath();
    if (path.empty()) return {};
    NoticeFile f;
    {
        NoticesLock lock;
        if (!lock.held()) return {};
        f = ReadFileLocked(path);
    }
    PruneNotices(f.notices, now_unix);
    std::reverse(f.notices.begin(), f.notices.end());
    return f.notices;
}

bool DismissNotice(uint64_t id) {
    const std::wstring path = NoticesPath();
    if (path.empty()) return false;
    NoticesLock lock;
    if (!lock.held()) return false;
    NoticeFile f = ReadFileLocked(path);
    if (!std::erase_if(f.notices, [id](const Notice& n) { return n.id == id; })) return false;
    return WriteFileLocked(path, f);
}

bool ClearNotices() {
    const std::wstring path = NoticesPath();
    if (path.empty()) return false;
    NoticesLock lock;
    if (!lock.held()) return false;
    NoticeFile f = ReadFileLocked(path);
    if (f.notices.empty()) return true;
    f.notices.clear();
    return WriteFileLocked(path, f);  // keeps next_id: an id the UI still shows never comes back
}

}  // namespace ombra
