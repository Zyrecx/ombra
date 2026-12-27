// Unsaved edits of saved clips (the kept range, the audio tracks switched off), in
// clip-edits.json in the data folder: ombra-ui ends with its overlay, so an edit held only in
// memory would be lost to every alt-tab. UI thread only; ombra-ui is the file's one writer.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ombra {

struct ClipEdit {
    double            in = 0.0, out = 0.0;  // seconds, presentation time
    std::vector<bool> tracks;               // per audio track, file order: whether it is kept
    bool operator==(const ClipEdit&) const = default;
};

class ClipEdits {
public:
    void Load();
    // `path`'s edit. None when the file's size isn't the one the edit was made on: Replace gives a
    // new file the original's name and times.
    std::optional<ClipEdit> Find(const std::wstring& path) const;
    // These write the file when something changed.
    void Keep(const std::wstring& path, const ClipEdit& edit);
    void Drop(const std::wstring& path);
    void Move(const std::wstring& from, const std::wstring& to);  // the clip was renamed

private:
    struct Entry {
        std::wstring path;
        uint64_t     bytes = 0;
        ClipEdit     edit;
    };
    void Reload();  // when the last Load couldn't read the file, so a write doesn't empty it
    bool Erase(const std::wstring& path);
    void Write() const;
    std::vector<Entry> entries_;  // oldest first
    bool               unread_ = false;  // the file is there but couldn't be read
};

std::wstring ClipEditsPath();  // empty without a data folder

}  // namespace ombra
